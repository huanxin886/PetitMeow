package com.aliothmoon.maafw.music

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import com.aliothmoon.maafw.MaaDispatchers
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.PI
import kotlin.math.ceil
import kotlin.math.exp
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 音频输出抽象，用于解耦 Android `AudioTrack` 与 JVM 离线单测。 */
interface AudioOutputSink {
    fun isAvailable(): Boolean

    fun playPcm16(
        samples: ShortArray,
        sampleRate: Int,
        startFrame: Int,
        onProgress: (playedFrame: Int, totalFrames: Int) -> Unit,
        isCancelled: () -> Boolean,
    )

    /** 主动中断正在进行的阻塞写入（如 `AudioTrack.WRITE_BLOCKING`），默认空实现供单测 Fake 省略。 */
    fun interrupt() {}
}

/**
 * 基于 Android [AudioTrack] 的流式 PCM16 输出实现。
 * 在无 Android 运行时的 JVM 单测环境下自动探测并优雅降级为不可用，绝不抛出未 mock 异常崩掉测试。
 */
class AndroidAudioTrackSink : AudioOutputSink {
    // 保护 activeTrack 的注册、打断与释放互斥，避免 pause/stop 与 release 并发竞态
    private val trackLock = Any()
    private var activeTrack: AudioTrack? = null

    override fun isAvailable(): Boolean = try {
        val minBuf = AudioTrack.getMinBufferSize(
            MusicPcmSynthesizer.DEFAULT_SAMPLE_RATE,
            AudioFormat.CHANNEL_OUT_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        minBuf > 0
    } catch (e: CancellationException) {
        throw e
    } catch (_: Throwable) {
        false
    }

    override fun interrupt() {
        synchronized(trackLock) {
            stopTrackQuietly(activeTrack)
        }
    }

    override fun playPcm16(
        samples: ShortArray,
        sampleRate: Int,
        startFrame: Int,
        onProgress: (playedFrame: Int, totalFrames: Int) -> Unit,
        isCancelled: () -> Boolean,
    ) {
        if (samples.isEmpty() || startFrame >= samples.size || isCancelled()) return
        val minBufBytes = AudioTrack.getMinBufferSize(
            sampleRate,
            AudioFormat.CHANNEL_OUT_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBufBytes <= 0) {
            throw IllegalStateException("AudioTrack unavailable (minBufferSize=$minBufBytes)")
        }

        val chunkFrames = 1024
        val bufferBytes = maxOf(minBufBytes, chunkFrames * 2 * 2)
        val track = AudioTrack.Builder()
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build(),
            )
            .setAudioFormat(
                AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(sampleRate)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                    .build(),
            )
            .setBufferSizeInBytes(bufferBytes)
            .setTransferMode(AudioTrack.MODE_STREAM)
            .build()

        try {
            synchronized(trackLock) {
                if (isCancelled()) return
                // 若上一场音轨尚未退出 finally，先立即打断再接管引用，杜绝双 AudioTrack 叠音
                stopTrackQuietly(activeTrack)
                activeTrack = track
                track.play()
            }
            var cursor = startFrame.coerceIn(0, samples.size)
            while (cursor < samples.size && !isCancelled()) {
                val count = min(chunkFrames, samples.size - cursor)
                val written = track.write(samples, cursor, count, AudioTrack.WRITE_BLOCKING)
                if (written <= 0 || isCancelled()) break
                cursor += written
                onProgress(cursor, samples.size)
            }
        } finally {
            synchronized(trackLock) {
                if (activeTrack === track) {
                    activeTrack = null
                }
                stopTrackQuietly(track)
                try {
                    track.release()
                } catch (e: CancellationException) {
                    throw e
                } catch (_: RuntimeException) {
                    // 忽略音轨底层释放时的状态异常
                }
            }
        }
    }

    private fun stopTrackQuietly(track: AudioTrack?) {
        if (track == null) return
        try {
            if (track.state == AudioTrack.STATE_INITIALIZED &&
                track.playState != AudioTrack.PLAYSTATE_STOPPED
            ) {
                track.pause()
                track.flush()
                track.stop()
            }
        } catch (e: CancellationException) {
            throw e
        } catch (_: RuntimeException) {
            // 忽略已被停止或状态竞态引发的平台异常
        }
    }
}

/** 离线合成器播放状态。 */
data class SynthPlaybackState(
    val isPlaying: Boolean = false,
    val isPaused: Boolean = false,
    val positionMs: Int = 0,
    val durationMs: Int = 0,
    val timbre: SynthTimbre = SynthTimbre.RECORDER,
    val activeKey: String? = null,
    val audioAvailable: Boolean = true,
    val errorCode: String? = null,
) {
    val progress: Float
        get() = if (durationMs <= 0) 0f else (positionMs.toFloat() / durationMs.toFloat()).coerceIn(0f, 1f)
}

/**
 * 纯 Kotlin 离线乐器 PCM16 合成器（木笛 / 吉他和弦扫弦 / 纯净正弦 / 沙锤 / 小鼓）。
 * 合成算法对齐 PC `instrumentSound.ts`，输出严格钳位在 [-32767, 32767]。
 */
object MusicPcmSynthesizer {
    const val DEFAULT_SAMPLE_RATE: Int = 22_050
    const val MAX_RENDER_DURATION_MS: Int = 300_000

    private const val TAU: Double = 2.0 * PI
    // 木笛 7 键基准音高（C5..B5，与 PC REFERENCE_PITCHES 一致）
    private val RECORDER_PITCHES = intArrayOf(72, 74, 76, 77, 79, 81, 83)
    // 吉他 7 键对应和弦组成音（C, Dm, Em, F, G, Am, G7）
    private val GUITAR_CHORDS = arrayOf(
        intArrayOf(48, 55, 60, 64),
        intArrayOf(50, 57, 62, 65),
        intArrayOf(52, 59, 64, 67),
        intArrayOf(53, 57, 60, 65),
        intArrayOf(43, 50, 59, 67),
        intArrayOf(45, 52, 60, 69),
        intArrayOf(43, 53, 59, 62),
    )

    /** 轻量估算时间轴合成后的总时长（毫秒），便于在后台合成前即时反馈 UI 进度条总长。 */
    fun estimateDurationMs(
        payload: MusicPlayTimelinePayload,
        timbre: SynthTimbre = SynthTimbre.fromInstrument(MusicInstrument.fromId(payload.instrument)),
    ): Int {
        if (payload.keys.isEmpty()) return 0
        return payload.keys.maxOf { event ->
            val tail = when (timbre) {
                SynthTimbre.GUITAR -> maxOf(event.holdMs, 640)
                SynthTimbre.MARACAS, SynthTimbre.SNARE -> maxOf(event.holdMs, 180)
                SynthTimbre.RECORDER, SynthTimbre.SINE -> event.holdMs
            }
            event.tMs + tail
        }.coerceAtMost(MAX_RENDER_DURATION_MS).coerceAtLeast(0)
    }

    fun renderTimelinePcm16(
        payload: MusicPlayTimelinePayload,
        timbre: SynthTimbre = SynthTimbre.fromInstrument(MusicInstrument.fromId(payload.instrument)),
        sampleRate: Int = DEFAULT_SAMPLE_RATE,
        isCancelled: () -> Boolean = { false },
    ): ShortArray {
        if (payload.keys.isEmpty() || isCancelled()) return ShortArray(0)
        val songMs = estimateDurationMs(payload, timbre)
        if (songMs <= 0 || isCancelled()) return ShortArray(0)

        val totalSamples = ceil(songMs.toDouble() * sampleRate / 1000.0).toInt().coerceAtLeast(1)
        val mix = FloatArray(totalSamples)
        var seed = 4721

        for (event in payload.keys) {
            if (isCancelled()) return ShortArray(0)
            if (event.tMs >= songMs) continue
            val musicKey = MusicKey.fromToken(event.key) ?: continue
            val keyIdx = musicKey.ordinal
            val startIdx = (event.tMs.toDouble() * sampleRate / 1000.0).roundToInt().coerceIn(0, totalSamples - 1)
            val sustainMs = when (timbre) {
                SynthTimbre.RECORDER, SynthTimbre.SINE -> event.holdMs.coerceAtLeast(38)
                SynthTimbre.GUITAR -> 640
                SynthTimbre.MARACAS, SynthTimbre.SNARE -> 175
            }
            val endIdx = min(totalSamples, ((event.tMs + sustainMs).toDouble() * sampleRate / 1000.0).roundToInt())
            if (endIdx <= startIdx) continue

            val freq = TileSequenceMapper.midiToFrequency(RECORDER_PITCHES[keyIdx].toDouble())
            val chordFreqs = if (timbre == SynthTimbre.GUITAR) {
                GUITAR_CHORDS[keyIdx].map { TileSequenceMapper.midiToFrequency(it.toDouble()) }
            } else {
                emptyList()
            }
            val strongPerc = musicKey == MusicKey.J

            for (i in startIdx until endIdx) {
                if (((i - startIdx) and 255) == 0 && isCancelled()) return ShortArray(0)
                val t = (i - startIdx).toDouble() / sampleRate.toDouble()
                seed = seed * 1664525 + 1013904223
                val noise = (seed.toUInt().toDouble() / 2147483648.0) - 1.0
                val sampleVal: Double = when (timbre) {
                    SynthTimbre.RECORDER -> {
                        val phase = TAU * freq * t + 0.15 * sin(33.0 * t)
                        0.38 * sin(phase) + 0.055 * sin(2.0 * phase) + 0.021 * sin(3.0 * phase) + 0.005 * noise
                    }
                    SynthTimbre.SINE -> {
                        0.42 * sin(TAU * freq * t)
                    }
                    SynthTimbre.GUITAR -> {
                        var sum = 0.0
                        for (j in chordFreqs.indices) {
                            val dt = t - j * 0.007
                            if (dt >= 0.0) {
                                sum += 0.146 * sin(TAU * chordFreqs[j] * dt) * exp(-6.0 * dt)
                            }
                        }
                        sum
                    }
                    SynthTimbre.MARACAS -> {
                        0.42 * noise * (if (strongPerc) 1.0 else 0.66) * exp(-25.0 * t)
                    }
                    SynthTimbre.SNARE -> {
                        val body = 0.40 * sin(TAU * (if (strongPerc) 260.0 else 172.0) * t)
                        (body + 0.42 * noise) * (if (strongPerc) 1.0 else 0.66) * exp(-25.0 * t)
                    }
                }
                val attackSlope = if (timbre == SynthTimbre.RECORDER || timbre == SynthTimbre.SINE) 78.0 else 850.0
                val env = min(1.0, min(t * attackSlope, (endIdx - i).toDouble() / (sampleRate * 0.012)))
                mix[i] += (sampleVal * env).toFloat()
            }
        }

        val out = ShortArray(totalSamples)
        for (i in 0 until totalSamples) {
            if ((i and 4095) == 0 && isCancelled()) return ShortArray(0)
            val clamped = mix[i].coerceIn(-1f, 1f)
            out[i] = (clamped * 32767f).roundToInt().coerceIn(-32767, 32767).toShort()
        }
        return out
    }

    /** 直接合成 [NoteEvent] 序列用于简谱或扒谱后试听。 */
    fun renderNotesPcm16(
        notes: List<NoteEvent>,
        timbre: SynthTimbre = SynthTimbre.SINE,
        sampleRate: Int = DEFAULT_SAMPLE_RATE,
    ): ShortArray {
        if (notes.isEmpty()) return ShortArray(0)
        val durationMs = ((notes.maxOf { it.end } * 1000.0).roundToInt()).coerceIn(1, MAX_RENDER_DURATION_MS)
        val totalSamples = ceil(durationMs.toDouble() * sampleRate / 1000.0).toInt().coerceAtLeast(1)
        val mix = FloatArray(totalSamples)

        for (note in notes) {
            val startIdx = (note.start * sampleRate).roundToInt().coerceIn(0, totalSamples - 1)
            val endIdx = min(totalSamples, (note.end * sampleRate).roundToInt())
            if (endIdx <= startIdx) continue
            val freq = if (note.frequency > 20.0) note.frequency else TileSequenceMapper.midiToFrequency(note.midi.toDouble())
            for (i in startIdx until endIdx) {
                val t = (i - startIdx).toDouble() / sampleRate.toDouble()
                val raw = when (timbre) {
                    SynthTimbre.RECORDER -> {
                        val phase = TAU * freq * t + 0.12 * sin(31.0 * t)
                        0.36 * sin(phase) + 0.05 * sin(2.0 * phase) + 0.02 * sin(3.0 * phase)
                    }
                    SynthTimbre.GUITAR -> {
                        (0.32 * sin(TAU * freq * t) + 0.12 * sin(TAU * 2.0 * freq * t)) * exp(-5.0 * t)
                    }
                    else -> 0.40 * sin(TAU * freq * t)
                }
                val env = min(1.0, min(t * 90.0, (endIdx - i).toDouble() / (sampleRate * 0.012)))
                mix[i] += (raw * env).toFloat()
            }
        }

        return ShortArray(totalSamples) { i ->
            val clamped = mix[i].coerceIn(-1f, 1f)
            (clamped * 32767f).roundToInt().coerceIn(-32767, 32767).toShort()
        }
    }
}

/**
 * 离线合成试听播放器：管理后台 PCM 渲染、播放/暂停/进度跳转/停止与生命周期回收。
 *
 * 通过单调递增代际号 [playbackGen] + 每场独立 [AtomicBoolean] 取消令牌 + [playbackSinkMutex] 串行推流，
 * 确保快拖进度条或连点切换时绝不出现双 `AudioTrack` 并发叠音与过期 UI 状态回写。
 */
class MusicSynthPlayer(
    private val sink: AudioOutputSink = AndroidAudioTrackSink(),
    private val externalScope: CoroutineScope? = null,
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
    private val defaultDispatcher: CoroutineDispatcher = MaaDispatchers.Default,
    private val sampleRate: Int = MusicPcmSynthesizer.DEFAULT_SAMPLE_RATE,
) {
    private val ownsScope: Boolean = externalScope == null
    private val scope: CoroutineScope = externalScope ?: CoroutineScope(SupervisorJob() + defaultDispatcher)

    private val _state = MutableStateFlow(SynthPlaybackState(audioAvailable = sink.isAvailable()))
    val state: StateFlow<SynthPlaybackState> = _state.asStateFlow()

    // 保护 playJob / activeCancelToken / cached* / _state 代际切换的轻量内存锁（严禁持锁做阻塞 I/O 或 PCM 合成）
    private val stateLock = Any()
    private val playbackGen = AtomicLong(0L)
    private val playbackSinkMutex = Mutex()
    private var activeCancelToken: AtomicBoolean? = null
    private var playJob: Job? = null
    private var cachedPayload: MusicPlayTimelinePayload? = null
    private var cachedSamples: ShortArray = ShortArray(0)
    private var cachedTimbre: SynthTimbre = SynthTimbre.RECORDER

    fun play(
        payload: MusicPlayTimelinePayload,
        timbre: SynthTimbre = SynthTimbre.fromInstrument(MusicInstrument.fromId(payload.instrument)),
        startOffsetMs: Int = 0,
    ) {
        if (!sink.isAvailable()) {
            stopInternal(resetPosition = false)
            val durMs = MusicPcmSynthesizer.estimateDurationMs(payload, timbre)
            synchronized(stateLock) {
                _state.value = SynthPlaybackState(
                    isPlaying = false,
                    isPaused = false,
                    positionMs = 0,
                    durationMs = durMs,
                    timbre = timbre,
                    audioAvailable = false,
                    errorCode = "audio_unavailable",
                )
            }
            return
        }

        val estimatedDurationMs = MusicPcmSynthesizer.estimateDurationMs(payload, timbre)
        if (payload.keys.isEmpty() || estimatedDurationMs <= 0) {
            stopInternal(resetPosition = false)
            synchronized(stateLock) {
                _state.update {
                    it.copy(
                        isPlaying = false,
                        isPaused = false,
                        positionMs = 0,
                        durationMs = 0,
                        activeKey = null,
                        errorCode = null,
                    )
                }
            }
            return
        }

        val myCancel = AtomicBoolean(false)
        val myGen: Long
        val prevJob: Job?
        val preCachedSamples: ShortArray?
        val initialDurationMs: Int
        val clampedStartMs: Int

        synchronized(stateLock) {
            activeCancelToken?.set(true)
            prevJob = playJob
            playJob = null
            myGen = playbackGen.incrementAndGet()
            activeCancelToken = myCancel

            if (cachedPayload == payload && cachedTimbre == timbre && cachedSamples.isNotEmpty()) {
                preCachedSamples = cachedSamples
            } else {
                cachedPayload = payload
                cachedTimbre = timbre
                cachedSamples = ShortArray(0)
                preCachedSamples = null
            }

            initialDurationMs = if (preCachedSamples != null) {
                ((preCachedSamples.size.toLong() * 1000L) / sampleRate).toInt().coerceAtLeast(1)
            } else {
                estimatedDurationMs
            }
            clampedStartMs = startOffsetMs.coerceIn(0, initialDurationMs)
            _state.value = SynthPlaybackState(
                isPlaying = true,
                isPaused = false,
                positionMs = clampedStartMs,
                durationMs = initialDurationMs,
                timbre = timbre,
                activeKey = activeKeyAt(payload, clampedStartMs),
                audioAvailable = true,
                errorCode = null,
            )
        }

        prevJob?.cancel()
        if (isGenerationActive(myGen, myCancel)) {
            sink.interrupt()
        }

        val job = scope.launch(context = defaultDispatcher, start = CoroutineStart.LAZY) {
            try {
                if (!isGenerationActive(myGen, myCancel)) return@launch

                // 在 defaultDispatcher 后台合成 PCM16，严禁在主线程同步阻塞，循环内持续响应代际取消
                val samples = preCachedSamples ?: MusicPcmSynthesizer.renderTimelinePcm16(
                    payload = payload,
                    timbre = timbre,
                    sampleRate = sampleRate,
                    isCancelled = { !isGenerationActive(myGen, myCancel) },
                ).also { rendered ->
                    if (rendered.isNotEmpty()) {
                        synchronized(stateLock) {
                            if (cachedPayload == payload &&
                                cachedTimbre == timbre &&
                                isGenerationActive(myGen, myCancel)
                            ) {
                                cachedSamples = rendered
                            }
                        }
                    }
                }

                if (!isGenerationActive(myGen, myCancel)) return@launch

                if (samples.isEmpty()) {
                    updateStateIfGenerationActive(myGen, myCancel) { prev ->
                        prev.copy(
                            isPlaying = false,
                            isPaused = false,
                            positionMs = 0,
                            durationMs = 0,
                            activeKey = null,
                            errorCode = null,
                        )
                    }
                    return@launch
                }

                val durationMs = ((samples.size.toLong() * 1000L) / sampleRate).toInt().coerceAtLeast(1)
                val effectiveStartMs = startOffsetMs.coerceIn(0, durationMs)
                val startFrame = ((effectiveStartMs.toLong() * sampleRate) / 1000L).toInt().coerceIn(0, samples.size)

                updateStateIfGenerationActive(myGen, myCancel) { prev ->
                    prev.copy(
                        positionMs = effectiveStartMs,
                        durationMs = durationMs,
                        activeKey = activeKeyAt(payload, effectiveStartMs),
                    )
                }

                // 核对代际有效后切 ioDispatcher 并通过互斥锁串行推流至 AudioTrack，彻底杜绝双轨叠音
                withContext(ioDispatcher) {
                    playbackSinkMutex.withLock {
                        if (!isGenerationActive(myGen, myCancel)) return@withLock
                        sink.playPcm16(
                            samples = samples,
                            sampleRate = sampleRate,
                            startFrame = startFrame,
                            onProgress = { playedFrame, totalFrames ->
                                if (!isGenerationActive(myGen, myCancel)) return@playPcm16
                                val posMs = if (totalFrames <= 0) {
                                    0
                                } else {
                                    ((playedFrame.toLong() * durationMs) / totalFrames).toInt()
                                }
                                updateStateIfGenerationActive(myGen, myCancel) { prev ->
                                    prev.copy(
                                        positionMs = posMs.coerceIn(0, durationMs),
                                        activeKey = activeKeyAt(payload, posMs),
                                    )
                                }
                            },
                            isCancelled = { !isGenerationActive(myGen, myCancel) },
                        )
                    }
                }

                if (isGenerationActive(myGen, myCancel)) {
                    updateStateIfGenerationActive(myGen, myCancel) { prev ->
                        prev.copy(
                            isPlaying = false,
                            isPaused = false,
                            positionMs = durationMs,
                            activeKey = null,
                        )
                    }
                }
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.w(e, "MusicSynthPlayer playback failed")
                updateStateIfGenerationActive(myGen, myCancel) { prev ->
                    prev.copy(
                        isPlaying = false,
                        isPaused = false,
                        activeKey = null,
                        errorCode = "playback_failed",
                    )
                }
            } finally {
                synchronized(stateLock) {
                    if (activeCancelToken === myCancel) {
                        playJob = null
                    }
                }
            }
        }

        val shouldStart = synchronized(stateLock) {
            if (isGenerationActive(myGen, myCancel)) {
                playJob = job
                true
            } else {
                false
            }
        }
        if (shouldStart) {
            job.start()
        } else {
            job.cancel()
        }
    }

    fun pause() {
        val prevJob: Job?
        val pauseGen: Long
        synchronized(stateLock) {
            if (!_state.value.isPlaying) return
            activeCancelToken?.set(true)
            activeCancelToken = null
            pauseGen = playbackGen.incrementAndGet()
            prevJob = playJob
            playJob = null
            _state.update { it.copy(isPlaying = false, isPaused = true, activeKey = null) }
        }
        prevJob?.cancel()
        if (playbackGen.get() == pauseGen) {
            sink.interrupt()
        }
    }

    fun resume() {
        val (payload, timbre, resumeMs) = synchronized(stateLock) {
            val current = _state.value
            val p = cachedPayload ?: return
            if (current.isPlaying) return
            val ms = if (current.positionMs >= current.durationMs) 0 else current.positionMs
            Triple(p, cachedTimbre, ms)
        }
        play(payload = payload, timbre = timbre, startOffsetMs = resumeMs)
    }

    fun seekTo(positionMs: Int) {
        val restartArgs: Triple<MusicPlayTimelinePayload, SynthTimbre, Int>? = synchronized(stateLock) {
            val current = _state.value
            val payload = cachedPayload ?: return
            val targetMs = positionMs.coerceIn(0, current.durationMs.coerceAtLeast(0))
            if (current.isPlaying) {
                Triple(payload, cachedTimbre, targetMs)
            } else {
                _state.update { it.copy(positionMs = targetMs, activeKey = activeKeyAt(payload, targetMs)) }
                null
            }
        }
        if (restartArgs != null) {
            play(payload = restartArgs.first, timbre = restartArgs.second, startOffsetMs = restartArgs.third)
        }
    }

    fun stop() {
        stopInternal(resetPosition = true)
    }

    fun release() {
        stopInternal(resetPosition = true)
        synchronized(stateLock) {
            cachedPayload = null
            cachedSamples = ShortArray(0)
        }
        if (ownsScope) {
            scope.cancel()
        }
    }

    private fun stopInternal(resetPosition: Boolean) {
        val prevJob: Job?
        val stopGen: Long
        synchronized(stateLock) {
            activeCancelToken?.set(true)
            activeCancelToken = null
            stopGen = playbackGen.incrementAndGet()
            prevJob = playJob
            playJob = null
            _state.update { prev ->
                prev.copy(
                    isPlaying = false,
                    isPaused = false,
                    positionMs = if (resetPosition) 0 else prev.positionMs,
                    activeKey = null,
                )
            }
        }
        prevJob?.cancel()
        if (playbackGen.get() == stopGen) {
            sink.interrupt()
        }
    }

    private fun isGenerationActive(gen: Long, cancelToken: AtomicBoolean): Boolean =
        gen == playbackGen.get() && !cancelToken.get()

    private inline fun updateStateIfGenerationActive(
        gen: Long,
        cancelToken: AtomicBoolean,
        transform: (SynthPlaybackState) -> SynthPlaybackState,
    ) {
        synchronized(stateLock) {
            if (!isGenerationActive(gen, cancelToken)) return
            _state.update(transform)
        }
    }

    private fun activeKeyAt(payload: MusicPlayTimelinePayload, positionMs: Int): String? =
        payload.keys.lastOrNull { ev -> positionMs >= ev.tMs && positionMs <= ev.tMs + ev.holdMs }?.key
}
