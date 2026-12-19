package com.aliothmoon.maafw.customseq

import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import java.io.File
import java.io.IOException

/**
 * 自定义动作序列本地 JSON 持久化仓库。
 * 按 (configId, taskInstanceId) 物理分目录隔离，防止不同方案与同名任务实例串用步骤（对齐 CUSTOM_ACTIONS.md 第 3/6 节）。
 */
class CustomSequenceStore(
    private val rootDir: File,
    private val clockMs: () -> Long = { System.currentTimeMillis() },
) {
    private val lock = Any()

    /** 保存前整组校验，非法序列绝不落盘；写入采用临时文件原子替换防止半写损坏。 */
    fun saveForInstance(
        configId: String,
        taskInstanceId: String,
        document: CustomSequenceDocument,
    ): Result<CustomSequenceDocument> = synchronized(lock) {
        val validation = CustomSequenceValidator.validate(document)
        if (!validation.isValid) {
            val first = validation.issues.first()
            return Result.failure(IllegalArgumentException("${first.code}: ${first.message}"))
        }
        val stamped = document.copy(updatedAtMs = clockMs())
        val target = instanceFile(configId, taskInstanceId)
        return writeAtomically(target, CustomSequenceCodec.encode(stamped)).map { stamped }
    }

    fun loadForInstance(
        configId: String,
        taskInstanceId: String,
    ): Result<CustomSequenceDocument?> = synchronized(lock) {
        val target = instanceFile(configId, taskInstanceId)
        readDocument(target)
    }

    fun deleteForInstance(configId: String, taskInstanceId: String): Boolean = synchronized(lock) {
        AtomicFileStore.deleteWithBackup(instanceFile(configId, taskInstanceId))
    }

    /** 冻结一份快照 JSON 字符串供后台运行计划消费，确保运行中编辑下一轮不污染当前轮次。 */
    fun freezeSnapshotJson(
        configId: String,
        taskInstanceId: String,
    ): Result<String?> = loadForInstance(configId, taskInstanceId).map { doc ->
        doc?.let { CustomSequenceCodec.encode(it) }
    }

    /** 保存命名模板到模板库，便于跨任务复用。 */
    fun savePreset(presetId: String, document: CustomSequenceDocument): Result<CustomSequenceDocument> =
        synchronized(lock) {
            val validation = CustomSequenceValidator.validate(document)
            if (!validation.isValid) {
                val first = validation.issues.first()
                return Result.failure(IllegalArgumentException("${first.code}: ${first.message}"))
            }
            val stamped = document.copy(id = sanitizeKey(presetId), updatedAtMs = clockMs())
            val target = presetFile(presetId)
            writeAtomically(target, CustomSequenceCodec.encode(stamped)).map { stamped }
        }

    fun listPresets(): List<CustomSequenceDocument> = synchronized(lock) {
        val dir = File(rootDir, "presets")
        if (!dir.isDirectory) return emptyList()
        return dir.listFiles { f -> f.isFile && f.extension == "json" }
            .orEmpty()
            .mapNotNull { file -> readDocument(file).getOrNull() }
            .sortedByDescending { it.updatedAtMs }
    }

    fun deletePreset(presetId: String): Boolean = synchronized(lock) {
        AtomicFileStore.deleteWithBackup(presetFile(presetId))
    }

    private fun instanceFile(configId: String, taskInstanceId: String): File {
        val safeConfig = sanitizeKey(configId)
        val safeTask = sanitizeKey(taskInstanceId)
        return File(File(File(rootDir, "instances"), safeConfig), "$safeTask.json")
    }

    private fun presetFile(presetId: String): File =
        File(File(rootDir, "presets"), "${sanitizeKey(presetId)}.json")

    private fun sanitizeKey(raw: String): String {
        val cleaned = buildString(raw.length) {
            for (ch in raw.trim()) {
                if (ch.isLetterOrDigit() || ch == '_' || ch == '-') {
                    append(ch)
                } else {
                    append('_')
                }
            }
        }
        return cleaned.ifEmpty { "default" }.take(64)
    }

    private fun readDocument(target: File): Result<CustomSequenceDocument?> {
        return when (
            val read = AtomicFileStore.readText(
                primaryFile = target,
                nowEpochMs = clockMs(),
                decoder = { raw -> CustomSequenceCodec.decode(raw).getOrThrow() },
            )
        ) {
            AtomicReadResult.NotFound -> Result.success(null)
            is AtomicReadResult.Loaded -> Result.success(read.value)
            is AtomicReadResult.RecoveredFromBackup -> Result.success(read.value)
            is AtomicReadResult.Corrupted -> Result.failure(
                IOException("[${read.errorCode}] ${read.message}", read.primaryError),
            )
        }
    }

    private fun writeAtomically(target: File, content: String): Result<Unit> {
        val result = AtomicFileStore.writeTextAtomic(
            target = target,
            content = content,
            maintainBackup = true,
            existingValidator = { raw -> CustomSequenceCodec.decode(raw).isSuccess },
        )
        return if (result.ok) {
            Result.success(Unit)
        } else {
            Result.failure(IOException(result.errorMessage ?: "Failed to write ${target.name}", result.cause))
        }
    }
}
