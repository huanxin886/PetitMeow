package com.aliothmoon.maafw.music

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import java.io.File
import java.util.UUID
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 本地持久化的用户曲谱与七音阶地砖模板。 */
@Serializable
data class SavedMusicTemplate(
    val id: String,
    val name: String,
    val createdAtMs: Long,
    val updatedAtMs: Long,
    val instrument: String = MusicInstrument.RECORDER.id,
    val bpm: Int = 120,
    val sheet: String = "",
    val notes: List<NoteEvent> = emptyList(),
    val anchorMidi: Int? = null,
    val tileKeys: List<String> = emptyList(),
    val sourceLabel: String = "",
)

/** 模板库磁盘持久化快照（含 schema 版本号）。 */
@Serializable
data class MusicTemplateSnapshot(
    val version: Int = 1,
    val templates: List<SavedMusicTemplate> = emptyList(),
)

/**
 * 用户曲谱与七音阶地砖模板原子持久化仓库。
 *
 * 复用全仓 [GuardedJsonStore]（原子写盘 + `.bak` 恢复 + 双损坏写阻断），
 * 仅在内存中保存净化后的音符与七音阶按键序列，不保存原始音频文件。
 */
class MusicTemplateStore(
    storageDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, "music"))

    private val lock = Any()
    private val storageFile = File(storageDir, FILE_NAME)
    private val jsonStore = GuardedJsonStore<MusicTemplateSnapshot>(
        storeName = "music_templates",
        fileProvider = { storageFile },
        decoder = { raw -> sanitizeSnapshot(AppJson.Lenient.decodeFromString(raw)) },
        encoder = { snap -> AppJson.DefaultEncoded.encodeToString(snap) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val isPersistBlocked: Boolean get() = jsonStore.isPersistBlocked

    fun loadAll(): List<SavedMusicTemplate> = synchronized(lock) {
        jsonStore.load()?.templates ?: emptyList()
    }

    fun saveAll(templates: List<SavedMusicTemplate>): Result<List<SavedMusicTemplate>> = synchronized(lock) {
        val sanitized = sanitizeTemplates(templates)
        jsonStore.saveResult(MusicTemplateSnapshot(version = 1, templates = sanitized)).map { sanitized }
    }

    fun upsertTemplate(template: SavedMusicTemplate): Result<List<SavedMusicTemplate>> = synchronized(lock) {
        val existing = jsonStore.load()?.templates ?: emptyList()
        val normalizedName = normalizeTemplateName(template.name)
        if (normalizedName.isEmpty()) {
            return@synchronized Result.failure(IllegalArgumentException("Template name is required"))
        }
        val clean = sanitizeSingle(template.copy(name = normalizedName))
            ?: return@synchronized Result.failure(IllegalArgumentException("Template requires at least one valid note or sheet"))

        val updated = ArrayList<SavedMusicTemplate>(existing.size + 1)
        var replaced = false
        for (item in existing) {
            if (item.id == clean.id) {
                updated.add(clean.copy(createdAtMs = item.createdAtMs, updatedAtMs = clock()))
                replaced = true
            } else {
                updated.add(item)
            }
        }
        if (!replaced) {
            updated.add(0, clean)
        }
        val capped = updated.take(MAX_TEMPLATES)
        jsonStore.saveResult(MusicTemplateSnapshot(version = 1, templates = capped)).map { capped }
    }

    fun createFromSheet(
        rawName: String,
        sheet: String,
        bpm: Int,
        instrument: MusicInstrument = MusicInstrument.RECORDER,
        anchorMidi: Int? = null,
        sourceLabel: String = "sheet",
    ): Result<SavedMusicTemplate> {
        val parsed = try {
            BuguSheetParser.parse(sheet, bpm.toDouble())
        } catch (e: BuguSheetException) {
            return Result.failure(e)
        }
        return createFromNotes(
            rawName = rawName,
            notes = parsed.notes,
            bpm = bpm,
            instrument = instrument,
            anchorMidi = anchorMidi,
            sheet = sheet.trim(),
            sourceLabel = sourceLabel,
        )
    }

    fun createFromNotes(
        rawName: String,
        notes: List<NoteEvent>,
        bpm: Int,
        instrument: MusicInstrument = MusicInstrument.RECORDER,
        anchorMidi: Int? = null,
        sheet: String? = null,
        sourceLabel: String = "transcribed",
    ): Result<SavedMusicTemplate> {
        val cleanNotes = notes.filter { isValidNote(it) }.take(MAX_NOTES_PER_TEMPLATE)
        if (cleanNotes.isEmpty()) {
            return Result.failure(IllegalArgumentException("Template needs at least one valid note"))
        }
        val existingNames = loadAll().map { it.name }
        val finalName = suggestTemplateName(rawName, existingNames, fallback = "Music Template")
        val sequence = TileSequenceMapper.buildTileSequence(cleanNotes, anchorMidi = anchorMidi)
        val tileKeys = sequence?.steps?.flatMap { step -> step.tiles.map { it.key } } ?: emptyList()
        val finalSheet = sheet?.takeIf { it.isNotBlank() }
            ?: sequence?.let { TileSequenceMapper.toSevenScaleSheet(it, bpm) }.orEmpty()
        val now = clock()
        val template = SavedMusicTemplate(
            id = UUID.randomUUID().toString(),
            name = finalName,
            createdAtMs = now,
            updatedAtMs = now,
            instrument = instrument.id,
            bpm = bpm.coerceIn(20, 400),
            sheet = finalSheet,
            notes = cleanNotes,
            anchorMidi = anchorMidi?.takeIf { it in TileSequenceMapper.ANCHOR_OPTIONS },
            tileKeys = tileKeys,
            sourceLabel = sourceLabel.trim().take(32),
        )
        return upsertTemplate(template).map { template }
    }

    fun renameTemplate(id: String, rawName: String): Result<List<SavedMusicTemplate>> = synchronized(lock) {
        val normalized = normalizeTemplateName(rawName)
        if (normalized.isEmpty()) {
            return@synchronized Result.failure(IllegalArgumentException("Template name is required"))
        }
        val existing = jsonStore.load()?.templates ?: emptyList()
        var found = false
        val now = clock()
        val next = existing.map { item ->
            if (item.id == id) {
                found = true
                item.copy(name = normalized, updatedAtMs = now)
            } else {
                item
            }
        }
        if (!found) return@synchronized Result.success(existing)
        jsonStore.saveResult(MusicTemplateSnapshot(version = 1, templates = next)).map { next }
    }

    fun updateAnchor(id: String, anchorMidi: Int?): Result<List<SavedMusicTemplate>> = synchronized(lock) {
        val validAnchor = anchorMidi?.takeIf { it in TileSequenceMapper.ANCHOR_OPTIONS }
        val existing = jsonStore.load()?.templates ?: emptyList()
        var changed = false
        val now = clock()
        val next = existing.map { item ->
            if (item.id == id && item.anchorMidi != validAnchor) {
                changed = true
                val seq = TileSequenceMapper.buildTileSequence(item.notes, anchorMidi = validAnchor)
                item.copy(
                    anchorMidi = validAnchor,
                    tileKeys = seq?.steps?.flatMap { s -> s.tiles.map { it.key } } ?: item.tileKeys,
                    updatedAtMs = now,
                )
            } else {
                item
            }
        }
        if (!changed) return@synchronized Result.success(existing)
        jsonStore.saveResult(MusicTemplateSnapshot(version = 1, templates = next)).map { next }
    }

    fun deleteTemplate(id: String): Result<List<SavedMusicTemplate>> = synchronized(lock) {
        val existing = jsonStore.load()?.templates ?: emptyList()
        val next = existing.filterNot { it.id == id }
        if (next.size == existing.size) return@synchronized Result.success(existing)
        jsonStore.saveResult(MusicTemplateSnapshot(version = 1, templates = next)).map { next }
    }

    companion object {
        const val FILE_NAME: String = "music_templates.json"
        const val MAX_TEMPLATES: Int = 100
        const val MAX_NAME_LENGTH: Int = 48
        const val MAX_NOTES_PER_TEMPLATE: Int = 30_000

        fun normalizeTemplateName(raw: String): String =
            raw.replace(Regex("\\s+"), " ").trim().take(MAX_NAME_LENGTH).trim()

        fun suggestTemplateName(
            baseName: String,
            existingNames: Iterable<String>,
            fallback: String = "Music",
        ): String {
            val stripped = baseName.replace('\\', '/').substringAfterLast('/').replace(Regex("\\.[^./]+$"), "")
            val clean = normalizeTemplateName(stripped).ifEmpty {
                normalizeTemplateName(fallback).ifEmpty { "Music" }
            }
            val used = existingNames.mapTo(HashSet()) { normalizeTemplateName(it) }
            if (clean !in used) return clean
            var suffixNum = 2
            while (true) {
                val suffix = " ($suffixNum)"
                val stem = clean.take((MAX_NAME_LENGTH - suffix.length).coerceAtLeast(1)).trimEnd()
                val candidate = "$stem$suffix"
                if (candidate !in used) return candidate
                suffixNum++
            }
        }

        private fun isValidNote(note: NoteEvent): Boolean =
            note.start.isFinite() &&
                note.end.isFinite() &&
                note.start >= 0.0 &&
                note.end > note.start &&
                note.midi in 0..127 &&
                note.frequency.isFinite() &&
                note.frequency > 0.0 &&
                note.confidence.isFinite()

        private fun sanitizeSnapshot(snapshot: MusicTemplateSnapshot): MusicTemplateSnapshot =
            MusicTemplateSnapshot(version = 1, templates = sanitizeTemplates(snapshot.templates))

        private fun sanitizeTemplates(list: List<SavedMusicTemplate>): List<SavedMusicTemplate> {
            val out = ArrayList<SavedMusicTemplate>(minOf(list.size, MAX_TEMPLATES))
            val seenIds = HashSet<String>()
            for (item in list) {
                val clean = sanitizeSingle(item) ?: continue
                if (seenIds.add(clean.id)) {
                    out.add(clean)
                    if (out.size >= MAX_TEMPLATES) break
                }
            }
            return out
        }

        private fun sanitizeSingle(item: SavedMusicTemplate): SavedMusicTemplate? {
            val id = item.id.trim()
            val name = normalizeTemplateName(item.name)
            if (id.isEmpty() || name.isEmpty()) return null
            val notes = item.notes
                .filter { isValidNote(it) }
                .take(MAX_NOTES_PER_TEMPLATE)
                .map { it.copy(confidence = it.confidence.coerceIn(0.0, 1.0)) }
            val sheet = item.sheet.trim().take(BuguSheetParser.MAX_SHEET_LENGTH)
            if (notes.isEmpty() && sheet.isEmpty()) return null
            val created = item.createdAtMs.coerceAtLeast(0L)
            val updated = maxOf(created, item.updatedAtMs)
            return item.copy(
                id = id,
                name = name,
                createdAtMs = created,
                updatedAtMs = updated,
                instrument = MusicInstrument.fromId(item.instrument).id,
                bpm = item.bpm.coerceIn(20, 400),
                sheet = sheet,
                notes = notes,
                anchorMidi = item.anchorMidi?.takeIf { it in TileSequenceMapper.ANCHOR_OPTIONS },
                tileKeys = item.tileKeys.mapNotNull { MusicKey.fromToken(it)?.symbol?.toString() },
            )
        }
    }
}
