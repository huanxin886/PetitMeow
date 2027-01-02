package com.aliothmoon.maafw.music

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

/** MIDI 导入错误码。 */
enum class MidiImportErrorCode {
    INVALID,
    UNSUPPORTED,
    NO_NOTES,
    FILE_TOO_LARGE,
}

class MidiImportException(
    val code: MidiImportErrorCode,
    message: String,
) : IllegalArgumentException(message)

/** 音频 WAV 扒谱错误码。 */
enum class WavTranscribeErrorCode {
    INVALID_WAV,
    UNSUPPORTED_FORMAT,
    FILE_TOO_LARGE,
    NO_MELODY,
}

class WavTranscribeException(
    val code: WavTranscribeErrorCode,
    message: String,
) : IllegalArgumentException(message)

/** MIDI 单个轨道/通道声部。 */
data class MidiPart(
    val track: Int,
    val channel: Int,
    val name: String,
    val program: Int,
    val notes: List<NoteEvent>,
)

/** SMF MIDI 解析与主旋律提取结果。 */
data class MidiImportResult(
    val parts: List<MidiPart>,
    val recommendedLeadIndex: Int,
    val selectedPartIndex: Int,
    val allNotes: List<NoteEvent>,
    val leadNotes: List<NoteEvent>,
    val durationSeconds: Double,
    val trackCount: Int,
    val tempoBpm: Int,
    val tileSequence: TileSequence,
    val sheetText: String,
)

/** 解码后的 16-bit PCM WAV 单声道数据。 */
data class WavPcmData(
    val sampleRate: Int,
    val channels: Int,
    val bitsPerSample: Int,
    val monoSamples: FloatArray,
    val durationSeconds: Double,
)

/** 离线 WAV 自相关/YIN 基频 F0 扒谱配置。 */
data class AudioTranscribeOptions(
    val minMidi: Int = 48,
    val maxMidi: Int = 88,
    val minNoteSeconds: Double = 0.06,
    val minPeriodicity: Double = 0.42,
    val yinThreshold: Double = 0.20,
)

/** 离线 WAV 扒谱结果（含检测音符、推定 BPM、七音阶地砖序列与简谱文本）。 */
data class AudioTranscriptionResult(
    val sampleRate: Int,
    val durationSeconds: Double,
    val notes: List<NoteEvent>,
    val estimatedBpm: Int,
    val tileSequence: TileSequence,
    val sheetText: String,
)

/**
 * 纯 Kotlin 离线 MIDI 解析器与 16-bit PCM WAV 基频 F0 扒谱引擎（零 Android 框架依赖，可在 JVM 单测直跑）。
 *
 * - MIDI：完整解析 SMF 0/1（PPQ 节拍、Running Status、变速 Meta 0x51、轨道名 Meta 0x03、FIFO 同音重击），
 *   按旋律覆盖率/重叠度/音域/乐器号自动推荐主旋律轨道并抽取单音主旋律线；
 * - WAV：解析 RIFF/WAVE 16-bit PCM 并混缩为单声道，经 16kHz 重采样 + 去直流 + YIN/归一化自相关 F0 估计
 *   + 中值平滑 + 能量谷重击切分，量化为七音阶地砖序列与布谷顺序谱。
 */
object MidiAndAudioTranscriber {
    const val MAX_MIDI_BYTES: Int = 12 * 1024 * 1024
    const val MAX_MIDI_NOTES: Int = 50_000
    const val MAX_WAV_BYTES: Int = 24 * 1024 * 1024

    private const val DEFAULT_TEMPO_US: Int = 500_000
    private const val TARGET_ANALYSIS_RATE: Int = 16_000
    private const val ANALYSIS_WINDOW: Int = 1024
    private const val ANALYSIS_HOP: Int = 320

    private val LEAD_NAME_REGEX = Regex("melody|vocal|lead|flute|recorder|solo|voice|main", RegexOption.IGNORE_CASE)

    private class ByteCursor(private val data: ByteArray) {
        var offset: Int = 0
        val remaining: Int get() = data.size - offset

        fun requireBytes(count: Int) {
            if (count < 0 || offset.toLong() + count.toLong() > data.size.toLong()) {
                throw MidiImportException(MidiImportErrorCode.INVALID, "Unexpected EOF while reading MIDI")
            }
        }

        fun readU8(): Int {
            requireBytes(1)
            return data[offset++].toInt() and 0xFF
        }

        fun readU16BE(): Int {
            requireBytes(2)
            val b0 = data[offset++].toInt() and 0xFF
            val b1 = data[offset++].toInt() and 0xFF
            return (b0 shl 8) or b1
        }

        fun readU32BE(): Long {
            requireBytes(4)
            val b0 = data[offset++].toLong() and 0xFFL
            val b1 = data[offset++].toLong() and 0xFFL
            val b2 = data[offset++].toLong() and 0xFFL
            val b3 = data[offset++].toLong() and 0xFFL
            return (b0 shl 24) or (b1 shl 16) or (b2 shl 8) or b3
        }

        fun readAsciiTag(): String {
            requireBytes(4)
            val tag = String(data, offset, 4, Charsets.US_ASCII)
            offset += 4
            return tag
        }

        fun skip(count: Int) {
            requireBytes(count)
            offset += count
        }

        fun readVarLen(): Int {
            var value = 0
            for (i in 0 until 4) {
                val b = readU8()
                value = (value shl 7) or (b and 0x7F)
                if ((b and 0x80) == 0) return value
            }
            throw MidiImportException(MidiImportErrorCode.INVALID, "Invalid MIDI VLQ integer")
        }

        fun sliceString(start: Int, length: Int): String =
            String(data, start, length, Charsets.UTF_8)
                .map { ch -> if (ch.code < 0x20) ' ' else ch }
                .joinToString("")
                .trim()
                .take(64)
    }

    private data class MutableMidiPart(
        val track: Int,
        val channel: Int,
        val name: String,
        var program: Int,
        val notes: MutableList<NoteEvent> = ArrayList(),
    )

    private data class RawMidiNote(
        val part: MutableMidiPart,
        val startTick: Long,
        val endTick: Long,
        val midi: Int,
        val velocity: Int,
    )

    private data class TempoEvent(
        val tick: Long,
        val usPerQuarter: Int,
    )

    private data class TempoSegment(
        val tick: Long,
        var usPerQuarter: Int,
        var startSeconds: Double,
    )

    /** 解析标准 SMF (Format 0/1) MIDI 字节流并推荐主旋律声部。 */
    fun parseMidi(bytes: ByteArray, preferredPartIndex: Int? = null): MidiImportResult {
        if (bytes.size > MAX_MIDI_BYTES) {
            throw MidiImportException(MidiImportErrorCode.FILE_TOO_LARGE, "MIDI exceeds $MAX_MIDI_BYTES bytes")
        }
        if (bytes.size < 14) {
            throw MidiImportException(MidiImportErrorCode.INVALID, "MIDI file is too short")
        }

        val cursor = ByteCursor(bytes)
        if (cursor.readAsciiTag() != "MThd") {
            throw MidiImportException(MidiImportErrorCode.INVALID, "Missing MThd header")
        }
        val headerLength = cursor.readU32BE()
        val headerEndLong = cursor.offset.toLong() + headerLength
        if (headerLength < 6L || headerEndLong > bytes.size.toLong()) {
            throw MidiImportException(MidiImportErrorCode.INVALID, "Invalid MThd header length")
        }
        val headerEnd = headerEndLong.toInt()
        val format = cursor.readU16BE()
        val trackCount = cursor.readU16BE()
        val division = cursor.readU16BE()
        cursor.offset = headerEnd

        if (format != 0 && format != 1) {
            throw MidiImportException(MidiImportErrorCode.UNSUPPORTED, "Unsupported MIDI format $format")
        }
        if ((division and 0x8000) != 0 || division == 0) {
            throw MidiImportException(MidiImportErrorCode.UNSUPPORTED, "SMPTE time division is unsupported")
        }
        if (trackCount == 0 || (format == 0 && trackCount != 1)) {
            throw MidiImportException(MidiImportErrorCode.INVALID, "Invalid MIDI track count $trackCount")
        }

        val partsMap = LinkedHashMap<Int, MutableMidiPart>()
        val rawNotes = ArrayList<RawMidiNote>()
        val tempoEvents = ArrayList<TempoEvent>()

        fun pushRawNote(note: RawMidiNote) {
            if (rawNotes.size >= MAX_MIDI_NOTES) {
                throw MidiImportException(MidiImportErrorCode.UNSUPPORTED, "MIDI note count exceeds $MAX_MIDI_NOTES")
            }
            rawNotes.add(note)
        }

        var parsedTracks = 0
        while (parsedTracks < trackCount && cursor.remaining >= 8) {
            val tag = cursor.readAsciiTag()
            val length = cursor.readU32BE()
            val chunkEndLong = cursor.offset.toLong() + length
            if (chunkEndLong > bytes.size.toLong()) {
                throw MidiImportException(MidiImportErrorCode.INVALID, "Corrupted MIDI chunk length")
            }
            val chunkEnd = chunkEndLong.toInt()
            if (tag != "MTrk") {
                cursor.offset = chunkEnd
                continue
            }

            parsedTracks++
            var tick = 0L
            var lastTick = 0L
            var runningStatus = 0
            var trackName = ""
            val programs = IntArray(16)
            val activeNotes = HashMap<Int, ArrayDeque<Pair<Long, Int>>>()

            fun partFor(channel: Int): MutableMidiPart {
                val mapKey = parsedTracks * 16 + channel
                return partsMap.getOrPut(mapKey) {
                    MutableMidiPart(
                        track = parsedTracks,
                        channel = channel + 1,
                        name = trackName,
                        program = programs[channel],
                    )
                }
            }

            while (cursor.offset < chunkEnd) {
                // 兼容部分导出器省略 0 delta-time 的末尾 End-of-Track 三字节
                if (chunkEnd - cursor.offset == 3 &&
                    (bytes[cursor.offset].toInt() and 0xFF) == 0xFF &&
                    (bytes[cursor.offset + 1].toInt() and 0xFF) == 0x2F &&
                    (bytes[cursor.offset + 2].toInt() and 0xFF) == 0x00
                ) {
                    break
                }
                tick += cursor.readVarLen().toLong()
                if (cursor.offset >= chunkEnd) {
                    throw MidiImportException(MidiImportErrorCode.INVALID, "Truncated MIDI event")
                }
                lastTick = tick
                var status = cursor.readU8()
                if (status < 0x80) {
                    if (runningStatus == 0) {
                        throw MidiImportException(MidiImportErrorCode.INVALID, "Missing running status byte")
                    }
                    status = runningStatus
                    cursor.offset--
                } else if (status < 0xF0) {
                    runningStatus = status
                }

                if (status == 0xFF) {
                    val metaType = cursor.readU8()
                    val metaLen = cursor.readVarLen()
                    if (metaLen < 0 || cursor.offset.toLong() + metaLen.toLong() > chunkEnd.toLong()) {
                        throw MidiImportException(MidiImportErrorCode.INVALID, "Truncated MIDI meta event")
                    }
                    val metaStart = cursor.offset
                    if (metaType == 0x03 && metaLen in 1..512) {
                        trackName = cursor.sliceString(metaStart, metaLen)
                    } else if (metaType == 0x51 && metaLen == 3) {
                        val us = (cursor.readU8() shl 16) or (cursor.readU8() shl 8) or cursor.readU8()
                        if (us > 0) tempoEvents.add(TempoEvent(tick = tick, usPerQuarter = us))
                    }
                    cursor.offset = metaStart + metaLen
                    runningStatus = 0
                    if (metaType == 0x2F) break
                    continue
                }

                if (status == 0xF0 || status == 0xF7) {
                    val sysexLen = cursor.readVarLen()
                    if (sysexLen < 0 || cursor.offset.toLong() + sysexLen.toLong() > chunkEnd.toLong()) {
                        throw MidiImportException(MidiImportErrorCode.INVALID, "Truncated MIDI SysEx event")
                    }
                    cursor.skip(sysexLen)
                    runningStatus = 0
                    continue
                }

                if (status > 0xF0) {
                    throw MidiImportException(MidiImportErrorCode.INVALID, "Unsupported system common MIDI status")
                }

                val kind = status and 0xF0
                val channel = status and 0x0F
                val data1 = cursor.readU8()
                val data2 = if (kind == 0xC0 || kind == 0xD0) 0 else cursor.readU8()
                if (cursor.offset > chunkEnd || data1 >= 128 || data2 >= 128) {
                    throw MidiImportException(MidiImportErrorCode.INVALID, "Invalid MIDI channel data byte")
                }

                if (kind == 0xC0) {
                    programs[channel] = data1
                    partsMap[parsedTracks * 16 + channel]?.program = data1
                }
                val noteKey = channel * 128 + data1
                if (kind == 0x90 && data2 > 0) {
                    val stack = activeNotes.getOrPut(noteKey) { ArrayDeque() }
                    stack.addLast(tick to data2)
                } else if (kind == 0x80 || (kind == 0x90 && data2 == 0)) {
                    val stack = activeNotes[noteKey]
                    val started = stack?.removeFirstOrNull()
                    if (started != null) {
                        pushRawNote(
                            RawMidiNote(
                                part = partFor(channel),
                                startTick = started.first,
                                endTick = tick,
                                midi = data1,
                                velocity = started.second,
                            ),
                        )
                    }
                    if (stack != null && stack.isEmpty()) {
                        activeNotes.remove(noteKey)
                    }
                }
            }

            // 兜底闭合轨道末尾未配对 Note-Off 的持续音
            val trackEndTick = max(lastTick, tick)
            for ((noteKey, stack) in activeNotes) {
                val channel = noteKey / 128
                val midi = noteKey % 128
                for ((startTick, velocity) in stack) {
                    if (trackEndTick > startTick) {
                        pushRawNote(
                            RawMidiNote(
                                part = partFor(channel),
                                startTick = startTick,
                                endTick = trackEndTick,
                                midi = midi,
                                velocity = velocity,
                            ),
                        )
                    }
                }
            }
            cursor.offset = chunkEnd
        }

        if (parsedTracks != trackCount) {
            throw MidiImportException(MidiImportErrorCode.INVALID, "Expected $trackCount MIDI tracks, found $parsedTracks")
        }
        if (rawNotes.isEmpty()) {
            throw MidiImportException(MidiImportErrorCode.NO_NOTES, "MIDI file contains no playable notes")
        }

        val segments = buildTempoSegments(division, tempoEvents)
        val allNotes = ArrayList<NoteEvent>(rawNotes.size)
        for (raw in rawNotes) {
            val start = tickToSeconds(raw.startTick, division, segments)
            val end = max(start + 0.001, tickToSeconds(raw.endTick, division, segments))
            val event = NoteEvent(
                start = start,
                end = end,
                midi = raw.midi,
                frequency = TileSequenceMapper.midiToFrequency(raw.midi.toDouble()),
                confidence = (raw.velocity / 127.0).coerceIn(0.25, 1.0),
            )
            raw.part.notes.add(event)
            allNotes.add(event)
        }

        val noteOrder = compareBy<NoteEvent>({ it.start }, { it.midi }, { it.end })
        allNotes.sortWith(noteOrder)

        val parts = partsMap.values
            .filter { it.notes.isNotEmpty() }
            .map { part ->
                part.notes.sortWith(noteOrder)
                MidiPart(
                    track = part.track,
                    channel = part.channel,
                    name = part.name,
                    program = part.program,
                    notes = part.notes.toList(),
                )
            }
        if (parts.isEmpty()) {
            throw MidiImportException(MidiImportErrorCode.NO_NOTES, "MIDI file contains no active voice parts")
        }

        val recommendedIndex = recommendLeadPartIndex(parts)
        val selectedIndex = preferredPartIndex?.takeIf { it in parts.indices } ?: recommendedIndex
        val tempoBpm = (60_000_000.0 / segments.first().usPerQuarter).roundToInt().coerceIn(20, 400)
        val leadNotes = extractMonophonicLead(parts[selectedIndex].notes)
        val sequence = TileSequenceMapper.buildTileSequence(leadNotes)
            ?: throw MidiImportException(MidiImportErrorCode.NO_NOTES, "Selected MIDI track has no mappable melody")
        val duration = allNotes.maxOfOrNull { it.end } ?: 0.0

        return MidiImportResult(
            parts = parts,
            recommendedLeadIndex = recommendedIndex,
            selectedPartIndex = selectedIndex,
            allNotes = allNotes,
            leadNotes = leadNotes,
            durationSeconds = duration,
            trackCount = parsedTracks,
            tempoBpm = tempoBpm,
            tileSequence = sequence,
            sheetText = TileSequenceMapper.toSevenScaleSheet(sequence, tempoBpm),
        )
    }

    /** 切换已解析 MIDI 的主旋律声部并重新生成地砖序列与简谱。 */
    fun selectMidiPart(parsed: MidiImportResult, partIndex: Int): MidiImportResult {
        val safeIdx = partIndex.coerceIn(0, parsed.parts.lastIndex)
        val leadNotes = extractMonophonicLead(parsed.parts[safeIdx].notes)
        val sequence = TileSequenceMapper.buildTileSequence(leadNotes) ?: parsed.tileSequence
        return parsed.copy(
            selectedPartIndex = safeIdx,
            leadNotes = leadNotes,
            tileSequence = sequence,
            sheetText = TileSequenceMapper.toSevenScaleSheet(sequence, parsed.tempoBpm),
        )
    }

    /** 将单声道浮点 PCM 编码为标准 16-bit PCM RIFF/WAVE 字节数组（便于导出试听及离线单测）。 */
    fun encodeWavPcm16(monoSamples: FloatArray, sampleRate: Int): ByteArray {
        require(sampleRate > 0) { "sampleRate must be positive" }
        val bytesPerSample = 2
        val dataSize = monoSamples.size * bytesPerSample
        val out = ByteArray(44 + dataSize)

        fun writeAscii(off: Int, text: String) {
            for (i in text.indices) out[off + i] = text[i].code.toByte()
        }

        fun writeU16LE(off: Int, value: Int) {
            out[off] = (value and 0xFF).toByte()
            out[off + 1] = ((value ushr 8) and 0xFF).toByte()
        }

        fun writeU32LE(off: Int, value: Int) {
            out[off] = (value and 0xFF).toByte()
            out[off + 1] = ((value ushr 8) and 0xFF).toByte()
            out[off + 2] = ((value ushr 16) and 0xFF).toByte()
            out[off + 3] = ((value ushr 24) and 0xFF).toByte()
        }

        writeAscii(0, "RIFF")
        writeU32LE(4, 36 + dataSize)
        writeAscii(8, "WAVE")
        writeAscii(12, "fmt ")
        writeU32LE(16, 16)
        writeU16LE(20, 1) // PCM
        writeU16LE(22, 1) // mono
        writeU32LE(24, sampleRate)
        writeU32LE(28, sampleRate * bytesPerSample)
        writeU16LE(32, bytesPerSample)
        writeU16LE(34, 16)
        writeAscii(36, "data")
        writeU32LE(40, dataSize)

        var off = 44
        for (s in monoSamples) {
            val clamped = s.coerceIn(-1f, 1f)
            val pcm = if (clamped < 0f) (clamped * 32768f).roundToInt() else (clamped * 32767f).roundToInt()
            val bounded = pcm.coerceIn(-32768, 32767)
            out[off++] = (bounded and 0xFF).toByte()
            out[off++] = ((bounded ushr 8) and 0xFF).toByte()
        }
        return out
    }

    /** 解码标准 16-bit PCM RIFF/WAVE（自动跳过非 fmt/data 扩展块并混缩多声道为单声道）。 */
    fun decodeWavPcm16(bytes: ByteArray): WavPcmData {
        if (bytes.size > MAX_WAV_BYTES) {
            throw WavTranscribeException(WavTranscribeErrorCode.FILE_TOO_LARGE, "WAV exceeds $MAX_WAV_BYTES bytes")
        }
        if (bytes.size < 44) {
            throw WavTranscribeException(WavTranscribeErrorCode.INVALID_WAV, "WAV header is truncated")
        }
        val riff = String(bytes, 0, 4, Charsets.US_ASCII)
        val wave = String(bytes, 8, 4, Charsets.US_ASCII)
        if (riff != "RIFF" || wave != "WAVE") {
            throw WavTranscribeException(WavTranscribeErrorCode.INVALID_WAV, "Not a RIFF/WAVE file")
        }

        fun readU16LE(off: Int): Int =
            (bytes[off].toInt() and 0xFF) or ((bytes[off + 1].toInt() and 0xFF) shl 8)

        fun readU32LE(off: Int): Long =
            (bytes[off].toLong() and 0xFFL) or
                ((bytes[off + 1].toLong() and 0xFFL) shl 8) or
                ((bytes[off + 2].toLong() and 0xFFL) shl 16) or
                ((bytes[off + 3].toLong() and 0xFFL) shl 24)

        var audioFormat = -1
        var channels = 0
        var sampleRate = 0
        var bitsPerSample = 0
        var dataOffset = -1
        var dataSize = 0

        var cursor = 12
        while (cursor + 8 <= bytes.size) {
            val chunkId = String(bytes, cursor, 4, Charsets.US_ASCII)
            val chunkSize = readU32LE(cursor + 4)
            val payloadStart = cursor + 8
            if (chunkSize < 0 || payloadStart + chunkSize > bytes.size.toLong()) {
                throw WavTranscribeException(WavTranscribeErrorCode.INVALID_WAV, "Corrupted WAV chunk '$chunkId'")
            }
            when (chunkId) {
                "fmt " -> {
                    if (chunkSize < 16) {
                        throw WavTranscribeException(WavTranscribeErrorCode.INVALID_WAV, "fmt chunk too short")
                    }
                    audioFormat = readU16LE(payloadStart)
                    channels = readU16LE(payloadStart + 2)
                    sampleRate = readU32LE(payloadStart + 4).toInt()
                    bitsPerSample = readU16LE(payloadStart + 14)
                }
                "data" -> {
                    dataOffset = payloadStart
                    dataSize = chunkSize.toInt()
                }
            }
            val paddedSize = chunkSize + (chunkSize and 1L)
            cursor = (payloadStart + paddedSize).toInt()
        }

        if (audioFormat < 0 || dataOffset < 0) {
            throw WavTranscribeException(WavTranscribeErrorCode.INVALID_WAV, "Missing fmt or data chunk in WAV")
        }
        if (audioFormat != 1 || bitsPerSample != 16 || channels !in 1..8 || sampleRate !in 8_000..192_000) {
            throw WavTranscribeException(
                WavTranscribeErrorCode.UNSUPPORTED_FORMAT,
                "Only 16-bit PCM WAV (1..8 channels, 8k..192kHz) is supported",
            )
        }

        val frameBytes = channels * 2
        val frameCount = dataSize / frameBytes
        if (frameCount <= 0) {
            throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "WAV contains zero PCM frames")
        }

        val mono = FloatArray(frameCount)
        var off = dataOffset
        val invChannels = 1.0f / (channels * 32768.0f)
        for (frame in 0 until frameCount) {
            var sum = 0
            for (ch in 0 until channels) {
                val lo = bytes[off++].toInt() and 0xFF
                val hi = bytes[off++].toInt()
                val sample = (hi shl 8) or lo
                sum += sample
            }
            mono[frame] = (sum * invChannels).coerceIn(-1f, 1f)
        }

        return WavPcmData(
            sampleRate = sampleRate,
            channels = channels,
            bitsPerSample = bitsPerSample,
            monoSamples = mono,
            durationSeconds = frameCount.toDouble() / sampleRate.toDouble(),
        )
    }

    /** 端到端离线解析 16-bit PCM WAV 并通过自相关/YIN 基频 F0 估计量化为 7 音阶序列。 */
    fun transcribeWav(
        bytes: ByteArray,
        options: AudioTranscribeOptions = AudioTranscribeOptions(),
        onCheckCancelled: () -> Unit = {},
    ): AudioTranscriptionResult {
        val wav = decodeWavPcm16(bytes)
        return transcribePcm(wav, options = options, onCheckCancelled = onCheckCancelled)
    }

    /** 对已解码的单声道 PCM 执行自相关/YIN 基频 F0 跟踪与 7 音阶量化。 */
    fun transcribePcm(
        wav: WavPcmData,
        options: AudioTranscribeOptions = AudioTranscribeOptions(),
        onCheckCancelled: () -> Unit = {},
    ): AudioTranscriptionResult {
        val (resampled, rate) = resampleMono(wav.monoSamples, wav.sampleRate, TARGET_ANALYSIS_RATE)
        if (resampled.size < ANALYSIS_WINDOW) {
            throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "Audio clip is too short for pitch tracking")
        }
        removeDcOffset(resampled)

        val hop = ANALYSIS_HOP
        val hopSeconds = hop.toDouble() / rate.toDouble()
        val frameCount = ((resampled.size - ANALYSIS_WINDOW) / hop) + 1
        if (frameCount <= 0) {
            throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "No analysis frames available")
        }

        val rms = DoubleArray(frameCount)
        for (i in 0 until frameCount) {
            if ((i and 31) == 0) onCheckCancelled()
            rms[i] = frameRms(resampled, i * hop, ANALYSIS_WINDOW)
        }
        val sortedRms = rms.sortedArray()
        val p90Rms = sortedRms[((sortedRms.size - 1) * 0.90).toInt().coerceIn(0, sortedRms.lastIndex)]
        val energyGate = max(0.008, p90Rms * 0.08)

        val minHz = TileSequenceMapper.midiToFrequency(options.minMidi - 0.5)
        val maxHz = TileSequenceMapper.midiToFrequency(options.maxMidi + 0.5)
        val lagMin = max(8, floor(rate / maxHz).toInt())
        val lagMax = min(ANALYSIS_WINDOW / 2 - 2, ceil(rate / minHz).toInt())
        if (lagMax <= lagMin + 2) {
            throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "Invalid F0 lag search range")
        }

        val rawMidi = IntArray(frameCount) { -1 }
        val rawConf = DoubleArray(frameCount)
        val diffBuf = DoubleArray(lagMax + 2)

        for (i in 0 until frameCount) {
            if ((i and 15) == 0) onCheckCancelled()
            if (rms[i] < energyGate) continue
            val estimate = estimateFrameF0YinAutocorr(
                samples = resampled,
                offset = i * hop,
                windowSize = ANALYSIS_WINDOW,
                sampleRate = rate,
                lagMin = lagMin,
                lagMax = lagMax,
                yinThreshold = options.yinThreshold,
                minPeriodicity = options.minPeriodicity,
                diffBuf = diffBuf,
            ) ?: continue
            val midi = TileSequenceMapper.frequencyToMidi(estimate.first).roundToInt()
            if (midi in options.minMidi..options.maxMidi) {
                rawMidi[i] = midi
                rawConf[i] = estimate.second
            }
        }

        // 1 帧空洞修补 + 3 帧中值滤波，抑制瞬态毛刺与半音抖动
        val smoothedMidi = rawMidi.copyOf()
        for (i in 1 until frameCount - 1) {
            if (smoothedMidi[i] < 0 && smoothedMidi[i - 1] >= 0 && smoothedMidi[i - 1] == smoothedMidi[i + 1]) {
                smoothedMidi[i] = smoothedMidi[i - 1]
                rawConf[i] = (rawConf[i - 1] + rawConf[i + 1]) * 0.5
            }
        }
        val filteredMidi = smoothedMidi.copyOf()
        for (i in 1 until frameCount - 1) {
            val a = smoothedMidi[i - 1]
            val b = smoothedMidi[i]
            val c = smoothedMidi[i + 1]
            if (a >= 0 && b >= 0 && c >= 0) {
                filteredMidi[i] = a + b + c - min(a, min(b, c)) - max(a, max(b, c))
            }
        }

        // 同音重击检测：在连续同音内寻找清晰 RMS 能量低谷切分音符
        val restrikes = HashSet<Int>()
        for (i in 2 until frameCount - 2) {
            val pitch = filteredMidi[i]
            if (pitch < 0 || filteredMidi[i - 2] != pitch || filteredMidi[i + 2] != pitch) continue
            val dip = rms[i]
            val leftPeak = max(rms[i - 2], rms[i - 1])
            val rightPeak = max(rms[i + 1], rms[i + 2])
            val sideMin = min(leftPeak, rightPeak)
            if (sideMin > energyGate * 1.5 && dip <= rms[i - 1] && dip < rms[i + 1] && dip < sideMin * 0.58) {
                restrikes.add(i + 1)
            }
        }

        val minFrames = max(2, ceil(options.minNoteSeconds / hopSeconds).toInt())
        val notes = ArrayList<NoteEvent>()
        var segStart = -1
        var segMidi = -1

        fun flushSegment(endIdx: Int) {
            if (segStart < 0 || segMidi < 0) return
            val len = endIdx - segStart
            if (len >= minFrames) {
                var confSum = 0.0
                for (k in segStart until endIdx) confSum += rawConf[k]
                val avgConf = (confSum / len).coerceIn(0.1, 1.0)
                val startSec = segStart * hopSeconds
                val endSec = min(wav.durationSeconds, endIdx * hopSeconds)
                if (endSec - startSec >= options.minNoteSeconds * 0.85) {
                    notes.add(
                        NoteEvent(
                            start = (startSec * 1000.0).roundToInt() / 1000.0,
                            end = (endSec * 1000.0).roundToInt() / 1000.0,
                            midi = segMidi,
                            frequency = TileSequenceMapper.midiToFrequency(segMidi.toDouble()),
                            confidence = (avgConf * 1000.0).roundToInt() / 1000.0,
                        ),
                    )
                }
            }
            segStart = -1
            segMidi = -1
        }

        for (i in 0 until frameCount) {
            val pitch = filteredMidi[i]
            if (pitch < 0) {
                flushSegment(i)
                continue
            }
            if (segStart < 0) {
                segStart = i
                segMidi = pitch
            } else if (pitch != segMidi || i in restrikes) {
                flushSegment(i)
                segStart = i
                segMidi = pitch
            }
        }
        flushSegment(frameCount)

        if (notes.isEmpty()) {
            throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "No clear melody detected in WAV audio")
        }

        val estimatedBpm = estimateBpmFromOnsets(notes)
        val sequence = TileSequenceMapper.buildTileSequence(notes)
            ?: throw WavTranscribeException(WavTranscribeErrorCode.NO_MELODY, "Unable to map detected notes to tiles")
        val sheetText = TileSequenceMapper.toSevenScaleSheet(sequence, estimatedBpm)

        return AudioTranscriptionResult(
            sampleRate = wav.sampleRate,
            durationSeconds = wav.durationSeconds,
            notes = notes,
            estimatedBpm = estimatedBpm,
            tileSequence = sequence,
            sheetText = sheetText,
        )
    }

    /**
     * 结合 YIN 累积均值归一化差分函数（CMNDF）与归一化自相关验证，在降低倍频/半频误判的同时精确估计 F0。
     */
    private fun estimateFrameF0YinAutocorr(
        samples: FloatArray,
        offset: Int,
        windowSize: Int,
        sampleRate: Int,
        lagMin: Int,
        lagMax: Int,
        yinThreshold: Double,
        minPeriodicity: Double,
        diffBuf: DoubleArray,
    ): Pair<Double, Double>? {
        val integrationLen = windowSize - lagMax
        if (integrationLen < 64) return null

        diffBuf[0] = 1.0
        var cumulativeSum = 0.0
        for (tau in 1..lagMax) {
            var diff = 0.0
            var j = 0
            while (j < integrationLen) {
                val delta = samples[offset + j] - samples[offset + j + tau]
                diff += delta * delta
                j++
            }
            cumulativeSum += diff
            diffBuf[tau] = if (cumulativeSum > 1e-12) (diff * tau) / cumulativeSum else 1.0
        }

        // 先找首个低于阈值的局部极小值（避免选中 2x/3x 倍周期导致八度下掉）
        var chosenTau = -1
        var tau = lagMin
        while (tau <= lagMax) {
            if (diffBuf[tau] < yinThreshold) {
                while (tau + 1 <= lagMax && diffBuf[tau + 1] < diffBuf[tau]) {
                    tau++
                }
                chosenTau = tau
                break
            }
            tau++
        }

        // 未命中低阈值时回退全局最优极小值（仅在 CMNDF < 0.32 时采信）
        if (chosenTau < 0) {
            var bestVal = 0.32
            for (k in lagMin..lagMax) {
                if (diffBuf[k] < bestVal) {
                    bestVal = diffBuf[k]
                    chosenTau = k
                }
            }
        }
        if (chosenTau < lagMin) return null

        // 三点抛物线插值精修延迟 lag
        val refinedTau = if (chosenTau > lagMin && chosenTau < lagMax) {
            val s0 = diffBuf[chosenTau - 1]
            val s1 = diffBuf[chosenTau]
            val s2 = diffBuf[chosenTau + 1]
            val denom = 2.0 * (2.0 * s1 - s2 - s0)
            if (abs(denom) > 1e-12) {
                chosenTau + ((s2 - s0) / denom).coerceIn(-0.5, 0.5)
            } else {
                chosenTau.toDouble()
            }
        } else {
            chosenTau.toDouble()
        }

        if (!refinedTau.isFinite() || refinedTau <= 0.0) return null

        // 归一化自相关复核周期性，拒绝宽带噪声
        val lagInt = chosenTau
        var dot = 0.0
        var e0 = 0.0
        var e1 = 0.0
        for (j in 0 until integrationLen) {
            val a = samples[offset + j].toDouble()
            val b = samples[offset + j + lagInt].toDouble()
            dot += a * b
            e0 += a * a
            e1 += b * b
        }
        val denomEnergy = sqrt(e0 * e1)
        val autocorr = if (denomEnergy > 1e-12) dot / denomEnergy else 0.0
        if (autocorr < minPeriodicity) return null

        val freqHz = sampleRate.toDouble() / refinedTau
        val confidence = ((1.0 - diffBuf[chosenTau]) * 0.6 + autocorr * 0.4).coerceIn(0.05, 1.0)
        return freqHz to confidence
    }

    private fun buildTempoSegments(ppq: Int, tempoEvents: List<TempoEvent>): List<TempoSegment> {
        val sorted = tempoEvents.sortedBy { it.tick }
        val segments = mutableListOf(TempoSegment(tick = 0L, usPerQuarter = DEFAULT_TEMPO_US, startSeconds = 0.0))
        for (ev in sorted) {
            if (ev.tick < 0 || ev.usPerQuarter <= 0) continue
            val last = segments.last()
            if (ev.tick == last.tick) {
                last.usPerQuarter = ev.usPerQuarter
            } else if (ev.tick > last.tick) {
                segments.add(TempoSegment(tick = ev.tick, usPerQuarter = ev.usPerQuarter, startSeconds = 0.0))
            }
        }
        for (i in 1 until segments.size) {
            val prev = segments[i - 1]
            val cur = segments[i]
            cur.startSeconds = prev.startSeconds +
                ((cur.tick - prev.tick).toDouble() / ppq.toDouble()) * (prev.usPerQuarter / 1_000_000.0)
        }
        return segments
    }

    private fun tickToSeconds(tick: Long, ppq: Int, segments: List<TempoSegment>): Double {
        var lo = 0
        var hi = segments.lastIndex
        while (lo < hi) {
            val mid = (lo + hi + 1) ushr 1
            if (segments[mid].tick <= tick) lo = mid else hi = mid - 1
        }
        val seg = segments[lo]
        return seg.startSeconds + ((tick - seg.tick).toDouble() / ppq.toDouble()) * (seg.usPerQuarter / 1_000_000.0)
    }

    private fun recommendLeadPartIndex(parts: List<MidiPart>): Int {
        var bestScore = Double.NEGATIVE_INFINITY
        var bestIndex = 0
        parts.forEachIndexed { idx, part ->
            if (part.channel == 10) return@forEachIndexed
            var end = 0.0
            var overlap = 0
            var coverage = 0.0
            var pitchSum = 0.0
            val pitches = HashSet<Int>()
            for (n in part.notes) {
                if (n.start < end - 0.035) overlap++
                coverage += max(0.0, n.end - max(n.start, end))
                end = max(end, n.end)
                pitchSum += n.midi
                pitches.add(n.midi)
            }
            val avgPitch = pitchSum / part.notes.size
            val score = 2.5 * (1.0 - overlap.toDouble() / part.notes.size) +
                0.55 * ln(1.0 + coverage) +
                min(1.0, pitches.size / 10.0) -
                max(0.0, 58.0 - avgPitch) / 7.0 -
                max(0.0, avgPitch - 84.0) / 10.0 +
                (if (part.program in 72..79) 0.6 else 0.0) +
                (if (LEAD_NAME_REGEX.containsMatchIn(part.name)) 1.6 else 0.0)
            if (score > bestScore) {
                bestScore = score
                bestIndex = idx
            }
        }
        return bestIndex
    }

    /** 从复音轨道中抽取单音主旋律线（同时起音优先选高音主声部，贴合常见旋律声部位置）。 */
    private fun extractMonophonicLead(notes: List<NoteEvent>): List<NoteEvent> {
        if (notes.size <= 1) return notes
        val sorted = notes.sortedWith(compareBy<NoteEvent>({ it.start }, { -it.midi }, { -it.confidence }))
        val lead = ArrayList<NoteEvent>(sorted.size)
        for (note in sorted) {
            val prev = lead.lastOrNull()
            if (prev != null && abs(note.start - prev.start) <= 0.035) {
                // 同一和弦起音：已按高音优先排序，保留更高音作为主旋律
                continue
            }
            lead.add(note)
        }
        return lead
    }

    private fun resampleMono(input: FloatArray, sampleRate: Int, targetRate: Int): Pair<FloatArray, Int> {
        if (sampleRate <= targetRate) {
            return input.copyOf() to sampleRate
        }
        val outLen = floor(input.size.toDouble() * targetRate / sampleRate).toInt().coerceAtLeast(1)
        val out = FloatArray(outLen)
        val step = sampleRate.toDouble() / targetRate.toDouble()
        for (i in 0 until outLen) {
            val pos = i * step
            val left = floor(pos).toInt().coerceIn(0, input.lastIndex)
            val right = min(input.lastIndex, left + 1)
            val frac = (pos - left).toFloat()
            out[i] = input[left] * (1f - frac) + input[right] * frac
        }
        return out to targetRate
    }

    private fun removeDcOffset(samples: FloatArray) {
        var sum = 0.0
        for (s in samples) sum += s
        val mean = (sum / max(1, samples.size)).toFloat()
        for (i in samples.indices) samples[i] -= mean
    }

    private fun frameRms(samples: FloatArray, offset: Int, length: Int): Double {
        var sumSq = 0.0
        for (i in 0 until length) {
            val v = samples[offset + i].toDouble()
            sumSq += v * v
        }
        return sqrt(sumSq / length)
    }

    private fun estimateBpmFromOnsets(notes: List<NoteEvent>): Int {
        if (notes.size < 2) return 120
        val intervals = ArrayList<Double>(notes.size - 1)
        for (i in 1 until notes.size) {
            val dt = notes[i].start - notes[i - 1].start
            if (dt in 0.12..2.0) intervals.add(dt)
        }
        if (intervals.isEmpty()) return 120
        intervals.sort()
        val medianIoi = intervals[intervals.size / 2]
        var bpm = 60.0 / medianIoi
        while (bpm < 60.0) bpm *= 2.0
        while (bpm > 180.0) bpm /= 2.0
        return bpm.roundToInt().coerceIn(40, 220)
    }
}
