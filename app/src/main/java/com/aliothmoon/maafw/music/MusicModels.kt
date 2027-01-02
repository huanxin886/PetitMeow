package com.aliothmoon.maafw.music

import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sqrt
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString

/** 移动端自动音乐工作台支持的乐器定义（与 C++ PetitMusicPlay 契约 1:1 对齐）。 */
enum class MusicInstrument(
    val id: String,
    val isPercussion: Boolean = false,
) {
    RECORDER("recorder"),
    GUITAR("guitar"),
    MARACAS("maracas", isPercussion = true),
    SNARE("snare", isPercussion = true),
    ;

    companion object {
        fun fromId(raw: String?): MusicInstrument {
            val normalized = raw?.trim()?.lowercase(Locale.ROOT)
            return entries.firstOrNull { it.id == normalized } ?: RECORDER
        }
    }
}

/** 离线合成试听音色（覆盖木笛、吉他、纯净正弦波与打击乐）。 */
enum class SynthTimbre(val id: String) {
    RECORDER("recorder"),
    GUITAR("guitar"),
    SINE("sine"),
    MARACAS("maracas"),
    SNARE("snare"),
    ;

    companion object {
        fun fromInstrument(instrument: MusicInstrument): SynthTimbre = when (instrument) {
            MusicInstrument.RECORDER -> RECORDER
            MusicInstrument.GUITAR -> GUITAR
            MusicInstrument.MARACAS -> MARACAS
            MusicInstrument.SNARE -> SNARE
        }
    }
}

/** 游戏内 7 音阶按键（Do..Ti 对应 A S D F J K L / 1..7）。 */
enum class MusicKey(
    val symbol: Char,
    val degree: Int,
    val semitoneOffset: Int,
    val solfege: String,
    val defaultMidi: Int,
) {
    A('A', 1, 0, "Do", 60),
    S('S', 2, 2, "Re", 62),
    D('D', 3, 4, "Mi", 64),
    F('F', 4, 5, "Fa", 65),
    J('J', 5, 7, "Sol", 67),
    K('K', 6, 9, "La", 69),
    L('L', 7, 11, "Ti", 71),
    ;

    companion object {
        val ORDERED: List<MusicKey> = entries

        fun fromSymbol(ch: Char): MusicKey? = when (ch.uppercaseChar()) {
            'A', '1' -> A
            'S', '2' -> S
            'D', '3' -> D
            'F', '4' -> F
            'J', '5' -> J
            'K', '6' -> K
            'L', '7' -> L
            else -> null
        }

        fun fromToken(token: String): MusicKey? {
            val trimmed = token.trim()
            if (trimmed.length != 1) return null
            return fromSymbol(trimmed[0])
        }
    }
}

/** 七音阶地砖（含高音 Do，对应 8 块物理音阶地砖，映射到 7 键乐器时高音 Do 折回 A）。 */
enum class TileId(
    val id: String,
    val index: Int,
    val offset: Int,
    val label: String,
    val high: Boolean,
    val key: MusicKey,
) {
    DO("do", 0, 0, "Do", false, MusicKey.A),
    RE("re", 1, 2, "Re", false, MusicKey.S),
    MI("mi", 2, 4, "Mi", false, MusicKey.D),
    FA("fa", 3, 5, "Fa", false, MusicKey.F),
    SOL("sol", 4, 7, "Sol", false, MusicKey.J),
    LA("la", 5, 9, "La", false, MusicKey.K),
    TI("ti", 6, 11, "Ti", false, MusicKey.L),
    DO_HIGH("doHigh", 7, 12, "Do+", true, MusicKey.A),
    ;

    companion object {
        fun fromId(raw: String): TileId? = entries.firstOrNull { it.id == raw }
    }
}

/** 单音符事件（绝对时间秒 + MIDI 音高 + 频率 + 置信度）。 */
@Serializable
data class NoteEvent(
    val start: Double,
    val end: Double,
    val midi: Int,
    val frequency: Double,
    val confidence: Double = 1.0,
) {
    val durationSeconds: Double get() = (end - start).coerceAtLeast(0.0)
}

/** 布谷小调公开曲库单首曲目元数据与顺序谱。 */
@Serializable
data class BuguSong(
    val id: String,
    val title: String,
    val bpm: Double,
    val sheet: String,
    val instrument: String = MusicInstrument.RECORDER.id,
    val subtitle: String? = null,
    val author: String? = null,
    val notes: String? = null,
    val tags: List<String> = emptyList(),
    val difficulty: Int? = null,
) {
    fun resolvedInstrument(): MusicInstrument = MusicInstrument.fromId(instrument)
}

/** 布谷小调曲库目录容器。 */
@Serializable
data class BuguCatalog(
    val songs: List<BuguSong>,
    val generatedAt: String? = null,
)

/** 单次音阶地砖命中详情。 */
@Serializable
data class TileHit(
    val tileId: String,
    val key: String,
    val sourceMidi: Int,
    val targetMidi: Int,
    val start: Double,
    val end: Double,
    val pitchShift: Int,
    val folded: Boolean,
    val deviation: Double,
    val confidence: Double,
)

/** 单个时间步（单音或至多两块同时踩下的地砖）。 */
@Serializable
data class TileStep(
    val index: Int,
    val start: Double,
    val end: Double,
    val tiles: List<TileHit>,
    val folded: Boolean,
    val collapsedCount: Int,
)

/** 同时踩踏的双地砖组合频次统计。 */
@Serializable
data class TileCombo(
    val key: String,
    val firstTileId: String,
    val secondTileId: String,
    val count: Int,
)

/** 完整七音阶地砖映射计划（与 PC `TilePlan` 核心算法对齐）。 */
@Serializable
data class TileSequence(
    val anchorMidi: Int,
    val tonicPitchClass: Int,
    val anchorName: String,
    val steps: List<TileStep>,
    val counts: Map<String, Int>,
    val combos: List<TileCombo>,
    val totalSteps: Int,
    val totalNotes: Int,
    val foldedCount: Int,
    val snappedCount: Int,
    val collapsedCount: Int,
    val droppedCount: Int,
    val cost: Double,
)

/** C++ `PetitMusicPlay` 触控时间轴单条事件载荷。 */
@Serializable
data class MusicPlayKeyEvent(
    @SerialName("t_ms")
    val tMs: Int,
    val key: String,
    @SerialName("hold_ms")
    val holdMs: Int,
)

/** C++ `PetitMusicPlay` 顶层 JSON 载荷 `{bpm, instrument, lead_in_ms, keys: [{t_ms, key, hold_ms}]}`。 */
@Serializable
data class MusicPlayTimelinePayload(
    val bpm: Int = 120,
    val instrument: String = MusicInstrument.RECORDER.id,
    @SerialName("lead_in_ms")
    val leadInMs: Int = MusicTimelineBuilder.DEFAULT_LEAD_IN_MS,
    val keys: List<MusicPlayKeyEvent>,
)

/** 包含载荷与界面摘要指标的演奏计划。 */
data class MusicPlaybackPlan(
    val payload: MusicPlayTimelinePayload,
    val songMs: Int,
    val totalDurationMs: Int,
    val foldedHits: Int,
    val mergedHits: Int,
    val skippedHits: Int,
    val tooManySteps: Boolean,
    val tooLong: Boolean,
) {
    val isPlayable: Boolean
        get() = payload.keys.isNotEmpty() && !tooManySteps && !tooLong

    fun toPlanJson(): String = MusicTimelineBuilder.encodePlanJson(payload)
}

/** 音高换算与七音阶地砖序列映射器（移植自 PC `tileMapping.ts`）。 */
object TileSequenceMapper {
    private val NOTE_NAMES = listOf("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B")
    private const val FOLD_PENALTY = 0.45
    private const val MISSING_TONIC_PENALTY = 0.25
    private const val ONSET_TOLERANCE_SECONDS = 0.09

    /** 工作台手动可选的主音 Do 范围（C3..C6）。 */
    val ANCHOR_OPTIONS: List<Int> = (48..84).toList()

    fun midiToFrequency(midi: Double): Double = 440.0 * 2.0.pow((midi - 69.0) / 12.0)

    fun frequencyToMidi(frequencyHz: Double): Double = 69.0 + 12.0 * (ln(frequencyHz / 440.0) / ln(2.0))

    fun midiNoteName(midi: Int): String {
        val pc = ((midi % 12) + 12) % 12
        val octave = floor(midi / 12.0).toInt() - 1
        return "${NOTE_NAMES[pc]}$octave"
    }

    fun pitchClassName(pitchClass: Int): String = NOTE_NAMES[((pitchClass % 12) + 12) % 12]

    private data class CandidateMatch(
        val tile: TileId,
        val targetMidi: Int,
        val pitchShift: Int,
        val deviation: Double,
        val folded: Boolean,
        val cost: Double,
    )

    private fun bestTileForMidi(midi: Int, anchorMidi: Int): CandidateMatch {
        var best: CandidateMatch? = null
        for (tile in TileId.entries) {
            val targetMidi = anchorMidi + tile.offset
            val octaveShift = ((midi - targetMidi) / 12.0).roundToInt()
            val deviation = abs(midi - (targetMidi + 12 * octaveShift)).toDouble()
            val folded = octaveShift != 0
            val cost = deviation + if (folded) FOLD_PENALTY else 0.0
            if (best == null || cost < best.cost - 1e-9 ||
                (abs(cost - best.cost) <= 1e-9 && tile.index < best.tile.index)
            ) {
                best = CandidateMatch(
                    tile = tile,
                    targetMidi = targetMidi,
                    pitchShift = targetMidi - midi,
                    deviation = deviation,
                    folded = folded,
                    cost = cost,
                )
            }
        }
        return best ?: error("TileId.entries must not be empty")
    }

    private val noteComparator = compareBy<NoteEvent>({ it.start }, { it.midi }, { it.end })

    private fun groupOnsets(sortedNotes: List<NoteEvent>): Pair<List<List<NoteEvent>>, Int> {
        val rawGroups = ArrayList<MutableList<NoteEvent>>()
        for (note in sortedNotes) {
            val current = rawGroups.lastOrNull()
            if (current == null ||
                note.start - current[0].start > ONSET_TOLERANCE_SECONDS ||
                note.start >= current[0].end - 0.012 ||
                (note.midi == current[0].midi && note.start - current[0].start > 0.015)
            ) {
                rawGroups.add(mutableListOf(note))
            } else {
                current.add(note)
            }
        }
        var droppedCount = 0
        val keptGroups = rawGroups.map { group ->
            if (group.size > 2) {
                droppedCount += group.size - 2
                group.sortedWith(compareByDescending<NoteEvent> { it.confidence }.then(noteComparator))
                    .take(2)
                    .sortedWith(noteComparator)
            } else {
                group.sortedWith(noteComparator)
            }
        }
        return keptGroups to droppedCount
    }

    /** 将检测或解析出的音符列表自动或按指定主音映射为七音阶地砖序列。 */
    fun buildTileSequence(
        notes: List<NoteEvent>,
        anchorMidi: Int? = null,
        tonicPitchClass: Int? = null,
    ): TileSequence? {
        if (notes.isEmpty()) return null
        val sortedNotes = notes.sortedWith(noteComparator)
        val (keptGroups, droppedCount) = groupOnsets(sortedNotes)
        val keptNotes = keptGroups.flatten()
        if (keptNotes.isEmpty()) return null

        val midis = keptNotes.map { it.midi }.sorted()
        val minMidi = midis.first().coerceAtLeast(0)
        val maxMidi = midis.last().coerceAtMost(127)
        val medianMidi = if (midis.size % 2 == 0) {
            (midis[midis.size / 2 - 1] + midis[midis.size / 2]) / 2.0
        } else {
            midis[midis.size / 2].toDouble()
        }

        val candidates: List<Int> = when {
            anchorMidi != null -> listOf(anchorMidi.coerceIn(0, 127))
            else -> {
                val forcedPc = tonicPitchClass?.let { ((it % 12) + 12) % 12 }
                ((minMidi - 12)..(maxMidi + 12)).filter { anchor ->
                    forcedPc == null || ((anchor % 12) + 12) % 12 == forcedPc
                }
            }
        }
        if (candidates.isEmpty()) return null

        val presentPitchClasses = keptNotes.mapTo(HashSet()) { ((it.midi % 12) + 12) % 12 }
        var bestAnchor = candidates.first()
        var bestMatches: List<List<CandidateMatch>> = emptyList()
        var bestCost = Double.POSITIVE_INFINITY
        var bestCenterDistance = Double.POSITIVE_INFINITY

        for (anchor in candidates) {
            val matchesByGroup = ArrayList<List<CandidateMatch>>(keptGroups.size)
            var cost = 0.0
            for (group in keptGroups) {
                val matches = group.map { bestTileForMidi(it.midi, anchor) }
                matchesByGroup.add(matches)
                for (j in matches.indices) {
                    val n = group[j]
                    val span = (n.end - n.start).coerceAtLeast(0.0)
                    val importance = (0.65 + 0.35 * n.confidence) * min(1.5, sqrt(span / 0.2))
                    cost += matches[j].cost * importance
                }
            }
            val tonicPresent = (((anchor % 12) + 12) % 12) in presentPitchClasses
            if (!tonicPresent) cost += MISSING_TONIC_PENALTY
            val roundedCost = (cost * 1e6).roundToInt() / 1e6
            val centerDistance = abs(anchor + 6.0 - medianMidi)
            if (roundedCost < bestCost - 1e-9 ||
                (abs(roundedCost - bestCost) <= 1e-9 && centerDistance < bestCenterDistance)
            ) {
                bestAnchor = anchor
                bestMatches = matchesByGroup
                bestCost = roundedCost
                bestCenterDistance = centerDistance
            }
        }

        val counts = LinkedHashMap<String, Int>().apply {
            for (tile in TileId.entries) put(tile.id, 0)
        }
        val comboCounts = LinkedHashMap<String, Triple<String, String, Int>>()
        val steps = ArrayList<TileStep>(keptGroups.size)
        var foldedCount = 0
        var snappedCount = 0
        var collapsedCount = 0

        for (groupIdx in keptGroups.indices) {
            val group = keptGroups[groupIdx]
            val matches = bestMatches[groupIdx]
            val byTile = LinkedHashMap<TileId, Pair<CandidateMatch, NoteEvent>>()
            var stepCollapsed = 0
            for (i in group.indices) {
                val match = matches[i]
                val note = group[i]
                val existing = byTile[match.tile]
                if (existing == null) {
                    byTile[match.tile] = match to note
                } else {
                    stepCollapsed++
                    if (note.confidence > existing.second.confidence) {
                        byTile[match.tile] = match to note
                    }
                }
            }

            val orderedEntries = byTile.values.sortedBy { it.first.tile.index }
            val hits = orderedEntries.map { (match, note) ->
                TileHit(
                    tileId = match.tile.id,
                    key = match.tile.key.symbol.toString(),
                    sourceMidi = note.midi,
                    targetMidi = match.targetMidi,
                    start = note.start,
                    end = note.end,
                    pitchShift = match.pitchShift,
                    folded = match.folded,
                    deviation = match.deviation,
                    confidence = note.confidence,
                )
            }
            for (hit in hits) {
                counts[hit.tileId] = (counts[hit.tileId] ?: 0) + 1
                if (hit.folded) foldedCount++
                if (hit.deviation > 0.01) snappedCount++
            }
            collapsedCount += stepCollapsed

            if (hits.size == 2) {
                val key = "${hits[0].tileId}+${hits[1].tileId}"
                val prev = comboCounts[key]
                comboCounts[key] = if (prev == null) {
                    Triple(hits[0].tileId, hits[1].tileId, 1)
                } else {
                    prev.copy(third = prev.third + 1)
                }
            }

            steps.add(
                TileStep(
                    index = steps.size,
                    start = group.minOf { it.start },
                    end = group.maxOf { it.end },
                    tiles = hits,
                    folded = hits.any { it.folded },
                    collapsedCount = stepCollapsed,
                ),
            )
        }

        val combos = comboCounts.entries.map { (key, triple) ->
            TileCombo(key = key, firstTileId = triple.first, secondTileId = triple.second, count = triple.third)
        }.sortedWith(
            compareByDescending<TileCombo> { it.count }
                .thenBy { TileId.fromId(it.firstTileId)?.index ?: 0 }
                .thenBy { TileId.fromId(it.secondTileId)?.index ?: 0 },
        )

        val totalNotes = steps.sumOf { it.tiles.size }
        val tonicPc = ((bestAnchor % 12) + 12) % 12
        val tonicPresent = tonicPc in presentPitchClasses

        return TileSequence(
            anchorMidi = bestAnchor,
            tonicPitchClass = tonicPc,
            anchorName = midiNoteName(bestAnchor),
            steps = steps,
            counts = counts,
            combos = combos,
            totalSteps = steps.size,
            totalNotes = totalNotes,
            foldedCount = foldedCount,
            snappedCount = snappedCount,
            collapsedCount = collapsedCount,
            droppedCount = droppedCount,
            cost = (bestCost - if (tonicPresent) 0.0 else MISSING_TONIC_PENALTY).coerceAtLeast(0.0),
        )
    }

    /** 将七音阶地砖序列按指定 BPM 量化为可读的布谷小调顺序谱（四分之一拍网格，4 拍一小节）。 */
    fun toSevenScaleSheet(sequence: TileSequence, bpm: Int = 120): String {
        if (sequence.steps.isEmpty()) return ""
        val safeBpm = bpm.coerceIn(20, 400)
        val secondsPerBeat = 60.0 / safeBpm
        val slotsPerBeat = 4
        val slotSeconds = secondsPerBeat / slotsPerBeat

        val endSeconds = sequence.steps.maxOf { it.end }
        val totalSlots = max(slotsPerBeat, ((endSeconds / slotSeconds).roundToInt() + slotsPerBeat - 1) / slotsPerBeat * slotsPerBeat)
            .coerceAtMost(8000)
        val grid = Array(totalSlots) { "0" }

        for (step in sequence.steps) {
            if (step.tiles.isEmpty()) continue
            val startSlot = (step.start / slotSeconds).roundToInt().coerceIn(0, totalSlots - 1)
            val endSlot = (step.end / slotSeconds).roundToInt().coerceIn(startSlot + 1, totalSlots)
            val token = if (step.tiles.size == 1) {
                step.tiles[0].key
            } else {
                "(${step.tiles.joinToString("") { it.key }})"
            }
            grid[startSlot] = token
            for (s in (startSlot + 1) until endSlot) {
                if (grid[s] == "0") {
                    grid[s] = "-"
                }
            }
        }

        val beatTokens = ArrayList<String>()
        var beatStart = 0
        while (beatStart < totalSlots) {
            val s0 = grid[beatStart]
            val s1 = grid.getOrElse(beatStart + 1) { "0" }
            val s2 = grid.getOrElse(beatStart + 2) { "0" }
            val s3 = grid.getOrElse(beatStart + 3) { "0" }
            val token = when {
                s1 == "-" && s2 == "-" && s3 == "-" -> s0
                s0 == "0" && s1 == "0" && s2 == "0" && s3 == "0" -> "0"
                s1 == "-" && s3 == "-" -> "[$s0$s2]"
                else -> "[$s0$s1$s2$s3]"
            }
            beatTokens.add(token)
            beatStart += slotsPerBeat
        }

        // 裁掉尾部的多余全休止拍，保持谱面干净
        while (beatTokens.size > 1 && beatTokens.last() == "0") {
            beatTokens.removeAt(beatTokens.lastIndex)
        }

        val sb = StringBuilder()
        for (i in beatTokens.indices) {
            if (i > 0) {
                if (i % 4 == 0) sb.append(" | ") else sb.append(' ')
            }
            sb.append(beatTokens[i])
        }
        return sb.toString()
    }
}

/** 将地砖计划 / 音符列表编译为 C++ `PetitMusicPlay` 可直接消费的时间轴载荷。 */
object MusicTimelineBuilder {
    const val DEFAULT_LEAD_IN_MS: Int = 1800
    const val MIN_EVENT_MS: Int = 45
    const val MAX_EVENT_MS: Int = 10_000
    const val PULSE_MS: Int = 70
    const val MIN_RETRIGGER_GAP_MS: Int = 24
    const val MAX_EVENTS: Int = 8_000
    const val MAX_DURATION_MS: Int = 300_000
    const val MAX_LEAD_IN_MS: Int = 5_000

    private data class MutableKeyEvent(
        val tMs: Int,
        val key: MusicKey,
        var holdMs: Int,
    )

    fun buildFromTileSequence(
        sequence: TileSequence,
        bpm: Int = 120,
        instrument: MusicInstrument = MusicInstrument.RECORDER,
        leadInMs: Int = DEFAULT_LEAD_IN_MS,
    ): MusicPlaybackPlan {
        val safeBpm = bpm.coerceIn(20, 400)
        val safeLeadIn = leadInMs.coerceIn(0, MAX_LEAD_IN_MS)
        val rawEvents = ArrayList<MutableKeyEvent>(sequence.steps.size)
        var foldedHits = 0
        var mergedHits = 0
        var previousMidi: Int? = null
        var previousEnd = 0.0

        for (step in sequence.steps) {
            if (step.tiles.isEmpty()) continue
            mergedHits += (step.tiles.size - 1).coerceAtLeast(0)

            val atMs: Int
            val key: MusicKey
            val holdMs: Int

            if (instrument.isPercussion) {
                atMs = (step.start * 1000.0).roundToInt().coerceAtLeast(0)
                val accent = step.tiles.maxOf { it.confidence } >= 0.78 || step.tiles.size > 1
                key = if (accent) MusicKey.J else MusicKey.F
                holdMs = PULSE_MS
            } else {
                val hit = selectPrimaryHit(
                    step = step,
                    previousMidi = if (previousMidi != null && step.start - previousEnd < 0.65) previousMidi else null,
                )
                previousMidi = hit.sourceMidi
                previousEnd = hit.end
                key = MusicKey.fromToken(hit.key) ?: MusicKey.A
                if (hit.folded || hit.tileId == TileId.DO_HIGH.id) {
                    foldedHits++
                }
                atMs = (hit.start * 1000.0).roundToInt().coerceAtLeast(0)
                val rawDur = ((hit.end * 1000.0).roundToInt() - atMs)
                holdMs = if (instrument == MusicInstrument.GUITAR) {
                    PULSE_MS
                } else {
                    rawDur.coerceIn(MIN_EVENT_MS, MAX_EVENT_MS)
                }
            }
            rawEvents.add(MutableKeyEvent(tMs = atMs, key = key, holdMs = holdMs))
        }

        rawEvents.sortWith(compareBy<MutableKeyEvent>({ it.tMs }, { it.key.ordinal }))

        val monophonic = instrument == MusicInstrument.RECORDER
        val kept = ArrayList<MutableKeyEvent>(rawEvents.size)
        val previousByKey = HashMap<MusicKey, MutableKeyEvent>(7)

        for (event in rawEvents) {
            val same = previousByKey[event.key]
            val prev = kept.lastOrNull()
            if (same != null && event.tMs - same.tMs < MIN_EVENT_MS + MIN_RETRIGGER_GAP_MS) {
                continue
            }
            if (monophonic && prev != null && event.tMs - prev.tMs < MIN_EVENT_MS) {
                continue
            }
            if (same != null) {
                same.holdMs = min(same.holdMs, event.tMs - same.tMs - MIN_RETRIGGER_GAP_MS)
            }
            if (monophonic && prev != null) {
                prev.holdMs = min(prev.holdMs, event.tMs - prev.tMs)
            }
            previousByKey[event.key] = event
            kept.add(event)
        }

        val finalEvents = kept.map { MusicPlayKeyEvent(tMs = it.tMs, key = it.key.symbol.toString(), holdMs = it.holdMs) }
        val songMs = finalEvents.maxOfOrNull { it.tMs + it.holdMs } ?: 0
        val totalDurationMs = songMs + safeLeadIn
        val payload = MusicPlayTimelinePayload(
            bpm = safeBpm,
            instrument = instrument.id,
            leadInMs = safeLeadIn,
            keys = finalEvents,
        )
        return MusicPlaybackPlan(
            payload = payload,
            songMs = songMs,
            totalDurationMs = totalDurationMs,
            foldedHits = foldedHits,
            mergedHits = mergedHits,
            skippedHits = (rawEvents.size - finalEvents.size).coerceAtLeast(0),
            tooManySteps = finalEvents.size > MAX_EVENTS,
            tooLong = totalDurationMs > MAX_DURATION_MS,
        )
    }

    fun buildFromNotes(
        notes: List<NoteEvent>,
        bpm: Int = 120,
        instrument: MusicInstrument = MusicInstrument.RECORDER,
        leadInMs: Int = DEFAULT_LEAD_IN_MS,
        anchorMidi: Int? = null,
    ): MusicPlaybackPlan {
        val sequence = TileSequenceMapper.buildTileSequence(notes, anchorMidi = anchorMidi)
            ?: return MusicPlaybackPlan(
                payload = MusicPlayTimelinePayload(
                    bpm = bpm.coerceIn(20, 400),
                    instrument = instrument.id,
                    leadInMs = leadInMs.coerceIn(0, MAX_LEAD_IN_MS),
                    keys = emptyList(),
                ),
                songMs = 0,
                totalDurationMs = leadInMs.coerceIn(0, MAX_LEAD_IN_MS),
                foldedHits = 0,
                mergedHits = 0,
                skippedHits = 0,
                tooManySteps = false,
                tooLong = false,
            )
        return buildFromTileSequence(sequence, bpm = bpm, instrument = instrument, leadInMs = leadInMs)
    }

    fun encodePlanJson(payload: MusicPlayTimelinePayload): String =
        AppJson.DefaultEncoded.encodeToString(payload)

    private fun selectPrimaryHit(step: TileStep, previousMidi: Int?): TileHit {
        if (step.tiles.size <= 1) return step.tiles.first()
        fun salience(hit: TileHit): Double {
            val leapPenalty = if (previousMidi == null) 0.0 else min(0.18, abs(hit.sourceMidi - previousMidi) * 0.018)
            return hit.confidence - leapPenalty
        }
        return step.tiles.sortedWith(
            compareByDescending<TileHit> { salience(it) }
                .thenByDescending { it.targetMidi }
                .thenByDescending { it.sourceMidi },
        ).first()
    }
}
