package com.aliothmoon.maafw.music

/** 布谷小调 / 7 音阶简谱解析错误码（由 UI 层映射到多语言字符串资源）。 */
enum class BuguSheetErrorCode {
    EMPTY,
    INVALID,
    TOO_LONG,
}

/** 简谱解析异常（异常正文固定英文，便于日志与单元测试排查）。 */
class BuguSheetException(
    val code: BuguSheetErrorCode,
    message: String,
) : IllegalArgumentException(message)

/** 解析完成的简谱结果。 */
data class ParsedBuguSheet(
    val notes: List<NoteEvent>,
    val totalBeats: Double,
    val durationSeconds: Double,
    val bpm: Double,
    val chordCount: Int = 0,
)

/**
 * 布谷小调 7 音阶顺序谱与简谱解析器。
 *
 * 语法约定：
 * - 音符：`A S D F J K L`（不区分大小写）或数字唱名 `1 2 3 4 5 6 7`（对应 C4..B4，MIDI 60..71）；
 * - 休止：`0`（终止前一个延音并占当前时间片）；
 * - 延音：`-` 或 `\u2014`（延长仍在发声的前一音符或和弦，可跨小节线 `|`）；
 * - 小节线：`|`（仅分隔视觉小节，不占拍）；
 * - 细分括号：`[S--L]` 将一拍等分为括号内的时间片；
 * - 和弦：`(AD)`、`{135}` 或 `A+D+J` 表示同一时间片同时发声的多个音符，后续 `-` 同时延长该和弦全部声部；
 * - 安全硬上限：曲谱文本 100,000 字符、解析音符 30,000 个。
 */
object BuguSheetParser {
    const val MAX_SHEET_LENGTH: Int = 100_000
    const val MAX_NOTES: Int = 30_000
    const val MAX_BPM: Double = 400.0

    private sealed interface SliceItem {
        data object Rest : SliceItem
        data object Sustain : SliceItem
        data class Notes(val midis: List<Int>) : SliceItem
    }

    private data class DraftNote(
        val midi: Int,
        val startBeat: Double,
        var durationBeats: Double,
    )

    /** 将单字符记谱键（A..L / 1..7）转换为 MIDI 音高，非音符返回 null。 */
    fun buguKeyToMidi(token: Char): Int? = MusicKey.fromSymbol(token)?.defaultMidi

    /** 将单字符字符串转换为 MIDI 音高。 */
    fun buguKeyToMidi(token: String): Int? = MusicKey.fromToken(token)?.defaultMidi

    /**
     * 解析布谷小调顺序谱或简谱为绝对时间 [NoteEvent] 序列。
     *
     * @throws BuguSheetException 空谱、非法语法/BPM 或超过 100k 字 / 30k 音符上限时抛出。
     */
    fun parse(sheet: String, bpm: Double): ParsedBuguSheet {
        if (!bpm.isFinite() || bpm <= 0.0 || bpm > MAX_BPM) {
            throw BuguSheetException(BuguSheetErrorCode.INVALID, "Invalid BPM: $bpm")
        }
        if (sheet.length > MAX_SHEET_LENGTH) {
            throw BuguSheetException(
                BuguSheetErrorCode.TOO_LONG,
                "Sheet exceeds maximum length of $MAX_SHEET_LENGTH characters",
            )
        }

        val tokens = tokenizeWhitespaceAndBars(sheet)
        if (tokens.isEmpty()) {
            throw BuguSheetException(BuguSheetErrorCode.EMPTY, "Sheet is empty")
        }

        val drafts = ArrayList<DraftNote>()
        var beat = 0.0
        var heldIndices = emptyList<Int>()
        var chordCount = 0

        for (token in tokens) {
            val slices = parseBeatToken(token)
            val step = 1.0 / slices.size
            for (slice in slices) {
                when (slice) {
                    SliceItem.Rest -> {
                        heldIndices = emptyList()
                    }
                    SliceItem.Sustain -> {
                        for (idx in heldIndices) {
                            drafts[idx].durationBeats += step
                        }
                    }
                    is SliceItem.Notes -> {
                        if (drafts.size + slice.midis.size > MAX_NOTES) {
                            throw BuguSheetException(
                                BuguSheetErrorCode.TOO_LONG,
                                "Sheet exceeds maximum limit of $MAX_NOTES notes",
                            )
                        }
                        if (slice.midis.size > 1) {
                            chordCount++
                        }
                        val newHeld = ArrayList<Int>(slice.midis.size)
                        for (midi in slice.midis) {
                            drafts.add(DraftNote(midi = midi, startBeat = beat, durationBeats = step))
                            newHeld.add(drafts.lastIndex)
                        }
                        heldIndices = newHeld
                    }
                }
                beat += step
            }
        }

        if (drafts.isEmpty()) {
            throw BuguSheetException(BuguSheetErrorCode.EMPTY, "Sheet contains no notes")
        }

        val secondsPerBeat = 60.0 / bpm
        val notes = drafts.map { draft ->
            val start = draft.startBeat * secondsPerBeat
            val end = (draft.startBeat + draft.durationBeats) * secondsPerBeat
            NoteEvent(
                start = start,
                end = end,
                midi = draft.midi,
                frequency = TileSequenceMapper.midiToFrequency(draft.midi.toDouble()),
                confidence = 1.0,
            )
        }

        return ParsedBuguSheet(
            notes = notes,
            totalBeats = beat,
            durationSeconds = beat * secondsPerBeat,
            bpm = bpm,
            chordCount = chordCount,
        )
    }

    private fun tokenizeWhitespaceAndBars(sheet: String): List<String> {
        val out = ArrayList<String>()
        val cur = StringBuilder()
        for (ch in sheet) {
            if (ch == '|' || ch.isWhitespace()) {
                if (cur.isNotEmpty()) {
                    out.add(cur.toString())
                    cur.setLength(0)
                }
            } else {
                cur.append(ch)
            }
        }
        if (cur.isNotEmpty()) {
            out.add(cur.toString())
        }
        return out
    }

    private fun parseBeatToken(token: String): List<SliceItem> {
        val inner: String = if (token.startsWith('[') || token.endsWith(']')) {
            if (!token.startsWith('[') || !token.endsWith(']') || token.length < 3) {
                throw BuguSheetException(BuguSheetErrorCode.INVALID, "Unmatched subdivision brackets in token: $token")
            }
            val body = token.substring(1, token.length - 1)
            if ('[' in body || ']' in body) {
                throw BuguSheetException(BuguSheetErrorCode.INVALID, "Nested subdivision brackets are not supported")
            }
            body
        } else {
            if ('[' in token || ']' in token) {
                throw BuguSheetException(BuguSheetErrorCode.INVALID, "Misplaced subdivision brackets in token: $token")
            }
            token
        }

        // 支持 A+D+J / 1+3+5 直接作为单时间片和弦（允许外包在 [...] 内外）
        if ('+' in inner && '(' !in inner && ')' !in inner && '{' !in inner && '}' !in inner) {
            return listOf(parsePlusChord(inner))
        }

        val slices = ArrayList<SliceItem>(inner.length)
        var i = 0
        while (i < inner.length) {
            val ch = inner[i]
            when (ch) {
                '0' -> {
                    slices.add(SliceItem.Rest)
                    i++
                }
                '-', '\u2014' -> {
                    slices.add(SliceItem.Sustain)
                    i++
                }
                '(', '{' -> {
                    val closeChar = if (ch == '(') ')' else '}'
                    val closeIdx = inner.indexOf(closeChar, startIndex = i + 1)
                    if (closeIdx < 0 || closeIdx == i + 1) {
                        throw BuguSheetException(
                            BuguSheetErrorCode.INVALID,
                            "Unclosed or empty chord group in token: $token",
                        )
                    }
                    val chordBody = inner.substring(i + 1, closeIdx)
                    slices.add(parseBracketChord(chordBody))
                    i = closeIdx + 1
                }
                ')', '}', '+' -> {
                    throw BuguSheetException(
                        BuguSheetErrorCode.INVALID,
                        "Unexpected symbol '$ch' in token: $token",
                    )
                }
                else -> {
                    val midi = buguKeyToMidi(ch)
                        ?: throw BuguSheetException(
                            BuguSheetErrorCode.INVALID,
                            "Unrecognized notation symbol '$ch'",
                        )
                    slices.add(SliceItem.Notes(listOf(midi)))
                    i++
                }
            }
        }
        if (slices.isEmpty()) {
            throw BuguSheetException(BuguSheetErrorCode.INVALID, "Empty beat token")
        }
        return slices
    }

    private fun parsePlusChord(expr: String): SliceItem.Notes {
        val parts = expr.split('+')
        if (parts.any { it.length != 1 }) {
            throw BuguSheetException(BuguSheetErrorCode.INVALID, "Malformed '+' chord expression: $expr")
        }
        val midis = LinkedHashSet<Int>()
        for (part in parts) {
            val midi = buguKeyToMidi(part[0])
                ?: throw BuguSheetException(BuguSheetErrorCode.INVALID, "Unrecognized chord note: $part")
            midis.add(midi)
        }
        return SliceItem.Notes(midis.toList())
    }

    private fun parseBracketChord(body: String): SliceItem.Notes {
        val midis = LinkedHashSet<Int>()
        for (ch in body) {
            if (ch == '+') continue
            val midi = buguKeyToMidi(ch)
                ?: throw BuguSheetException(BuguSheetErrorCode.INVALID, "Unrecognized chord note: '$ch'")
            midis.add(midi)
        }
        if (midis.isEmpty()) {
            throw BuguSheetException(BuguSheetErrorCode.INVALID, "Chord group has no valid notes")
        }
        return SliceItem.Notes(midis.toList())
    }
}
