package com.aliothmoon.maafw.maa

import android.annotation.SuppressLint
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.MediaRecorder
import android.media.projection.MediaProjection
import android.os.Build
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 通用低开销游戏音频采集器（供 C++ KnockDetector 检测钓鱼碰钩声，对齐上游 MaaPetit PR #964）：
 * - 无障碍/MediaProjection 场景优先使用 Android 10+ AudioPlaybackCaptureConfiguration 捕获游戏内音频；
 * - Root/Shizuku 特权进程场景尝试 REMOTE_SUBMIX 回环捕获；
 * - 任一权限缺失、设备静音或 ROM 不支持时均静默降级为纯视觉等咬钩，绝不崩溃或阻塞任务。
 */
internal class FishingAudioCapture(
    private val lib: PetitInProcAgentLibrary,
) : AutoCloseable {
    private val running = AtomicBoolean(false)
    @Volatile
    private var worker: Thread? = null
    @Volatile
    private var record: AudioRecord? = null

    fun start(): Boolean {
        if (!running.compareAndSet(false, true)) return false
        val rec = createBestEffortAudioRecord()
        if (rec == null) {
            running.set(false)
            runCatching { lib.petit_agent_inproc_set_audio_active(0) }
            return false
        }
        record = rec
        val t = Thread({
            val chunk = ShortArray(CHUNK_SAMPLES)
            var activeSignaled = false
            try {
                rec.startRecording()
                runCatching { lib.petit_agent_inproc_set_audio_active(1) }
                activeSignaled = true
                while (running.get()) {
                    val read = rec.read(chunk, 0, chunk.size)
                    if (read > 0) {
                        runCatching {
                            lib.petit_agent_inproc_feed_audio_pcm16(chunk, read, SAMPLE_RATE_HZ)
                        }
                    } else if (read < 0) {
                        break
                    }
                }
            } catch (_: Throwable) {
                // 采集异常时静默降级纯视觉，不干扰主任务。
            } finally {
                if (activeSignaled) {
                    runCatching { lib.petit_agent_inproc_set_audio_active(0) }
                }
                runCatching { rec.stop() }
                runCatching { rec.release() }
                record = null
                running.set(false)
            }
        }, "PetitFishingAudio").apply {
            isDaemon = true
            start()
        }
        worker = t
        return true
    }

    override fun close() {
        running.set(false)
        val rec = record
        if (rec != null) {
            runCatching { rec.stop() }
        }
        val t = worker
        worker = null
        if (t != null && t !== Thread.currentThread()) {
            runCatching { t.join(250L) }
        }
        runCatching { lib.petit_agent_inproc_set_audio_active(0) }
    }

    @SuppressLint("MissingPermission")
    private fun createBestEffortAudioRecord(): AudioRecord? {
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE_HZ,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBuf <= 0) return null
        val bufBytes = maxOf(minBuf * 2, CHUNK_SAMPLES * 2 * 4)
        val fmt = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(SAMPLE_RATE_HZ)
            .setChannelMask(AudioFormat.CHANNEL_IN_MONO)
            .build()

        // 1. 优先尝试 MediaProjection AudioPlaybackCapture（Android 10+，零 Root 需求）
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val proj: MediaProjection? = runCatching {
                ScreenCaptureSession.activeMediaProjection()
            }.getOrNull()
            if (proj != null) {
                val rec = runCatching {
                    val cfg = AudioPlaybackCaptureConfiguration.Builder(proj)
                        .addMatchingUsage(AudioAttributes.USAGE_GAME)
                        .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                        .build()
                    AudioRecord.Builder()
                        .setAudioFormat(fmt)
                        .setBufferSizeInBytes(bufBytes)
                        .setAudioPlaybackCaptureConfig(cfg)
                        .build()
                }.getOrNull()
                if (rec != null && rec.state == AudioRecord.STATE_INITIALIZED) {
                    return rec
                }
                runCatching { rec?.release() }
            }
        }

        // 2. Root / Shizuku 特权进程尝试 REMOTE_SUBMIX 回环捕获（跨设备通用，失败静默降级）
        val submixRec = runCatching {
            AudioRecord.Builder()
                .setAudioSource(MediaRecorder.AudioSource.REMOTE_SUBMIX)
                .setAudioFormat(fmt)
                .setBufferSizeInBytes(bufBytes)
                .build()
        }.getOrNull()
        if (submixRec != null && submixRec.state == AudioRecord.STATE_INITIALIZED) {
            return submixRec
        }
        runCatching { submixRec?.release() }
        return null
    }

    companion object {
        private const val SAMPLE_RATE_HZ = 48000
        private const val CHUNK_SAMPLES = 960 // 20 ms @ 48 kHz
    }
}
