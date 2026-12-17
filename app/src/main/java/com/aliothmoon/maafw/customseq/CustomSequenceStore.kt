package com.aliothmoon.maafw.customseq

import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption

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
        if (!target.isFile) return Result.success(null)
        val raw = try {
            target.readText(StandardCharsets.UTF_8)
        } catch (e: IOException) {
            return Result.failure(e)
        }
        return CustomSequenceCodec.decode(raw)
    }

    fun deleteForInstance(configId: String, taskInstanceId: String): Boolean = synchronized(lock) {
        val target = instanceFile(configId, taskInstanceId)
        !target.exists() || target.delete()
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
            .mapNotNull { file ->
                val raw = runCatching { file.readText(StandardCharsets.UTF_8) }.getOrNull() ?: return@mapNotNull null
                CustomSequenceCodec.decode(raw).getOrNull()
            }
            .sortedByDescending { it.updatedAtMs }
    }

    fun deletePreset(presetId: String): Boolean = synchronized(lock) {
        val target = presetFile(presetId)
        !target.exists() || target.delete()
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

    private fun writeAtomically(target: File, content: String): Result<Unit> {
        return try {
            val parent = target.parentFile
            if (parent != null && !parent.exists() && !parent.mkdirs()) {
                return Result.failure(IOException("Failed to create directory: ${parent.absolutePath}"))
            }
            val tmp = File(parent, "${target.name}.tmp")
            tmp.writeText(content, StandardCharsets.UTF_8)
            try {
                Files.move(
                    tmp.toPath(),
                    target.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
            Result.success(Unit)
        } catch (e: IOException) {
            Result.failure(e)
        }
    }
}
