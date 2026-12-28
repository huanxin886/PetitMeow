package com.aliothmoon.maafw.maa

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.os.Build
import android.os.Process
import android.os.SystemClock
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import java.lang.reflect.InvocationTargetException
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.abs
import kotlin.math.sqrt

internal enum class AudioCaptureBackend(val wireName: String) {
    AUDIO_POLICY("AudioPolicy"),
    MEDIA_PROJECTION("MediaProjection"),
    NONE("None"),
}

internal data class AudioReadDiagSnapshot(
    val reads: Long,
    val zeroReads: Long,
    val maxAbsPcm: Int,
    val rmsMax: Double,
    val shortReads: Long,
    val errors: Long,
    val lastErr: String,
)

/** 采集线程读帧诊断累计器（零 Android 依赖，供运行期摘要与纯 JVM 单测共用）。 */
internal class AudioReadDiagAccumulator {
    var reads: Long = 0L
        private set
    var zeroReads: Long = 0L
        private set
    var maxAbsPcm: Int = 0
        private set
    var rmsMax: Double = 0.0
        private set
    var shortReads: Long = 0L
        private set
    var errors: Long = 0L
        private set
    var lastErr: String = "none"
        private set

    fun onReadSamples(chunk: ShortArray, read: Int, expectedSize: Int) {
        if (read == 0) {
            zeroReads++
            return
        }
        if (read < 0) {
            onReadError(read)
            return
        }
        reads++
        if (read < expectedSize) {
            shortReads++
        }
        var blockMaxAbs = 0
        var sumSq = 0.0
        val count = minOf(read, chunk.size)
        for (i in 0 until count) {
            val s = chunk[i].toInt()
            // 先扩宽到 Int 再取绝对值，防止 Short.MIN_VALUE (-32768) 溢出成负数。
            val a = abs(s)
            if (a > blockMaxAbs) blockMaxAbs = a
            val d = s.toDouble()
            sumSq += d * d
        }
        if (blockMaxAbs == 0) {
            zeroReads++
        }
        if (blockMaxAbs > maxAbsPcm) {
            maxAbsPcm = blockMaxAbs
        }
        if (count > 0) {
            val rms = sqrt(sumSq / count.toDouble()) / PCM16_FULL_SCALE
            if (rms > rmsMax) {
                rmsMax = rms
            }
        }
    }

    fun onReadError(rc: Int) {
        errors++
        lastErr = "read_rc_$rc"
    }

    fun onException(stage: String, t: Throwable) {
        errors++
        lastErr = "${stage}:${describeCaptureThrowable(t)}"
    }

    fun snapshot(): AudioReadDiagSnapshot = AudioReadDiagSnapshot(
        reads = reads,
        zeroReads = zeroReads,
        maxAbsPcm = maxAbsPcm,
        rmsMax = rmsMax,
        shortReads = shortReads,
        errors = errors,
        lastErr = lastErr,
    )

    fun formatSummary(event: String, backend: AudioCaptureBackend): String = String.format(
        Locale.US,
        "FishingAudioCapture: %s path=%s reads=%d zeroReads=%d maxAbsPcm=%d rmsMax=%.6f shortReads=%d errors=%d lastErr=%s",
        event,
        backend.wireName,
        reads,
        zeroReads,
        maxAbsPcm,
        rmsMax,
        shortReads,
        errors,
        lastErr,
    )

    private companion object {
        const val PCM16_FULL_SCALE = 32768.0
    }
}

/**
 * 将反射或系统音频异常压缩为单行纯 ASCII 简短描述（类名 + 截断后的非敏感消息），
 * 严禁输出堆栈路径或任意非 ASCII 字符，确保安全落入日志并通过 i18n 静态检查。
 */
internal fun describeCaptureThrowable(t: Throwable): String {
    val root = (t as? InvocationTargetException)?.targetException ?: t
    val name = root.javaClass.simpleName.ifBlank { "Throwable" }
    val rawMsg = root.message.orEmpty()
    if (rawMsg.isBlank()) return name
    val redacted = rawMsg
        .replace(SENSITIVE_ID_RE, "$1=<redacted>")
        .replace(SENSITIVE_PATH_RE, "<path>")
    val clean = buildString(minOf(redacted.length, MAX_ERR_REASON_CHARS)) {
        var prevSpace = false
        for (ch in redacted) {
            if (length >= MAX_ERR_REASON_CHARS) break
            val mapped = when {
                ch == '\r' || ch == '\n' || ch == '\t' -> ' '
                ch.code in 0x20..0x7E -> ch
                else -> '?'
            }
            if (mapped == ' ') {
                if (!prevSpace && isNotEmpty()) {
                    append(' ')
                    prevSpace = true
                }
            } else {
                append(mapped)
                prevSpace = false
            }
        }
    }.trim()
    return if (clean.isEmpty()) name else "$name($clean)"
}

private const val MAX_ERR_REASON_CHARS = 96
private const val MAX_LOG_TOKEN_CHARS = 128
private val SENSITIVE_ID_RE = Regex("""\b([a-z_]*uid|pid|user_?id)\s*[=:]?\s*\d+""", RegexOption.IGNORE_CASE)
private val SENSITIVE_PATH_RE = Regex("""/(?:[A-Za-z0-9._@-]+/)*[A-Za-z0-9._@-]+""")

/** 将拼入日志的包名/标识清洗为无空白、单行纯 ASCII token，防止换行或非 ASCII 注入。 */
internal fun sanitizeCaptureLogToken(raw: String?, fallback: String = "known_default"): String {
    val trimmed = raw?.trim().orEmpty()
    if (trimmed.isEmpty()) return fallback
    val clean = buildString(minOf(trimmed.length, MAX_LOG_TOKEN_CHARS)) {
        for (ch in trimmed) {
            if (length >= MAX_LOG_TOKEN_CHARS) break
            when {
                ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ' -> append('_')
                ch.code in 0x21..0x7E -> append(ch)
                else -> append('?')
            }
        }
    }
    return clean.ifEmpty { fallback }
}

/**
 * 通用低开销、严格非独占旁路游戏音频采集器（供 C++ KnockDetector 检测钓鱼碰钩声，对齐上游 MaaPetit PR #964）：
 * - 无障碍/MediaProjection 场景使用 Android 10+ AudioPlaybackCaptureConfiguration 旁路复制游戏内音频；
 * - Root/Shizuku 特权进程场景使用 Android 10+ AudioPolicy + AudioMix (ROUTE_FLAG_LOOP_BACK | ROUTE_FLAG_RENDER)
 *   非独占旁路混音，严禁使用会劫持并静音系统外放的 REMOTE_SUBMIX；
 * - 动态通过 PackageManager 解析目标游戏 UID（支持官服 / B服 / 国际服及自定义包名），
 *   仅匹配游戏自身音频流，避免同设备播放音乐或视频干扰碰钩声检测；
 * - 任一权限缺失、设备静音或 ROM 不支持时记录结构化英文诊断日志并降级纯视觉等咬钩，绝不影响系统音频或阻塞任务。
 */
internal class FishingAudioCapture(
    private val lib: PetitInProcAgentLibrary,
    private val appContext: Context? = null,
    private val targetPackage: String? = null,
) : AutoCloseable {
    private class CaptureHandle(
        val record: AudioRecord,
        val backend: AudioCaptureBackend,
        val targetPkgTag: String,
        val uidCount: Int,
        val channelMask: Int,
        val registerPolicyRc: Int?,
        val recordState: Int,
        private val onRelease: (() -> Unit)? = null,
    ) {
        private val released = AtomicBoolean(false)

        fun stopRecord() {
            try {
                record.stop()
            } catch (e: Throwable) {
                rethrowIfFatal(e)
                // AudioRecord 未进入录音态或已被并发释放时 stop() 抛 IllegalStateException 属预期竞态
            }
        }

        fun release() {
            if (!released.compareAndSet(false, true)) return
            try {
                record.stop()
            } catch (e: Throwable) {
                rethrowIfFatal(e)
            }
            try {
                record.release()
            } catch (e: Throwable) {
                rethrowIfFatal(e)
                Ln.w("FishingAudioCapture: record release failed path=${backend.wireName} err=${describeCaptureThrowable(e)}")
            }
            onRelease?.let { cleanup ->
                try {
                    cleanup()
                } catch (e: Throwable) {
                    rethrowIfFatal(e)
                    Ln.w("FishingAudioCapture: backend cleanup failed path=${backend.wireName} err=${describeCaptureThrowable(e)}")
                }
            }
        }
    }

    private val lifecycleLock = Any()
    private val running = AtomicBoolean(false)
    @Volatile
    private var worker: Thread? = null
    @Volatile
    private var handle: CaptureHandle? = null

    fun isRunning(): Boolean = running.get()

    fun start(): Boolean = synchronized(lifecycleLock) {
        if (!running.compareAndSet(false, true)) return@synchronized false
        val cap = createNonExclusiveCapture()
        if (cap == null) {
            running.set(false)
            runCatching { lib.petit_agent_inproc_set_audio_active(0) }
            return@synchronized false
        }
        handle = cap
        val t = Thread({
            val chunk = ShortArray(CHUNK_SAMPLES)
            val diag = AudioReadDiagAccumulator()
            var activeSignaled = false
            var feedErrLogged = false
            val startedMs = SystemClock.elapsedRealtime()
            var nextPeriodicLogMs = startedMs + INITIAL_HEALTH_SUMMARY_MS
            try {
                cap.record.startRecording()
                val feedRateHz = cap.record.sampleRate.takeIf { it in 8000..192000 } ?: SAMPLE_RATE_HZ
                Ln.i(
                    "FishingAudioCapture: started path=${cap.backend.wireName} " +
                        "targetPkg=${cap.targetPkgTag} uidCount=${cap.uidCount} " +
                        "sampleRate=$feedRateHz channelMask=${cap.channelMask} " +
                        "registerPolicyRc=${cap.registerPolicyRc ?: "na"} recordState=${cap.recordState}",
                )
                runCatching { lib.petit_agent_inproc_set_audio_active(1) }
                    .onFailure { e ->
                        rethrowIfFatal(e)
                        diag.onException("set_active", e)
                        Ln.w("FishingAudioCapture: set_audio_active(1) failed err=${describeCaptureThrowable(e)}")
                    }
                activeSignaled = true
                while (running.get()) {
                    val read = cap.record.read(chunk, 0, chunk.size)
                    if (read > 0) {
                        diag.onReadSamples(chunk, read, chunk.size)
                        try {
                            lib.petit_agent_inproc_feed_audio_pcm16(chunk, read, feedRateHz)
                        } catch (e: Throwable) {
                            rethrowIfFatal(e)
                            diag.onException("feed", e)
                            if (!feedErrLogged) {
                                feedErrLogged = true
                                Ln.w("FishingAudioCapture: feed_pcm16 failed path=${cap.backend.wireName} err=${describeCaptureThrowable(e)}")
                            }
                        }
                    } else if (read == 0) {
                        diag.onReadSamples(chunk, 0, chunk.size)
                    } else {
                        diag.onReadError(read)
                        if (running.get()) {
                            Ln.w("FishingAudioCapture: read error path=${cap.backend.wireName} rc=$read")
                        }
                        break
                    }
                    val nowMs = SystemClock.elapsedRealtime()
                    if (nowMs >= nextPeriodicLogMs) {
                        Ln.i(diag.formatSummary("stats", cap.backend))
                        nextPeriodicLogMs = nowMs + PERIODIC_SUMMARY_INTERVAL_MS
                    }
                }
            } catch (e: Throwable) {
                rethrowIfFatal(e)
                diag.onException("loop", e)
                Ln.w("FishingAudioCapture: worker failed path=${cap.backend.wireName} err=${describeCaptureThrowable(e)}")
            } finally {
                Ln.i(diag.formatSummary("stopped", cap.backend))
                cap.release()
                if (handle === cap) {
                    if (activeSignaled) {
                        runCatching { lib.petit_agent_inproc_set_audio_active(0) }
                    }
                    handle = null
                }
                if (worker === Thread.currentThread()) {
                    running.set(false)
                }
            }
        }, "PetitFishingAudio").apply {
            isDaemon = true
        }
        worker = t
        t.start()
        true
    }

    fun stop() {
        // 先置停并打断阻塞的 AudioRecord.read，再在 lifecycleLock 下回收线程与 AudioPolicy，避免 start/stop 竞态泄漏
        running.set(false)
        handle?.stopRecord()
        synchronized(lifecycleLock) {
            running.set(false)
            val cap = handle
            cap?.stopRecord()
            val t = worker
            worker = null
            if (t != null && t !== Thread.currentThread()) {
                runCatching { t.join(250L) }
            }
            cap?.release()
            handle = null
            runCatching { lib.petit_agent_inproc_set_audio_active(0) }
        }
    }

    override fun close() {
        stop()
    }

    @SuppressLint("MissingPermission")
    private fun createNonExclusiveCapture(): CaptureHandle? {
        val pkgTag = sanitizeCaptureLogToken(GameServerPackageResolver.normalizePackageName(targetPackage))
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            Ln.i("FishingAudioCapture: disabled path=${AudioCaptureBackend.NONE.wireName} reason=sdk_below_29 sdk=${Build.VERSION.SDK_INT} targetPkg=$pkgTag")
            return null
        }
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE_HZ,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBuf <= 0) {
            Ln.w("FishingAudioCapture: init failed path=${AudioCaptureBackend.NONE.wireName} reason=invalid_min_buf minBuf=$minBuf sampleRate=$SAMPLE_RATE_HZ channelMask=${AudioFormat.CHANNEL_IN_MONO} targetPkg=$pkgTag")
            return null
        }
        val bufBytes = maxOf(minBuf * 2, CHUNK_SAMPLES * 2 * 4)
        val fmt = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(SAMPLE_RATE_HZ)
            .setChannelMask(AudioFormat.CHANNEL_IN_MONO)
            .build()

        // 1. 优先尝试 MediaProjection AudioPlaybackCapture（Android 10+，原生非独占旁路）
        val proj: MediaProjection? = try {
            ScreenCaptureSession.activeMediaProjection()
        } catch (e: Throwable) {
            rethrowIfFatal(e)
            Ln.w("FishingAudioCapture: query MediaProjection failed targetPkg=$pkgTag err=${describeCaptureThrowable(e)}")
            null
        }
        if (proj != null) {
            val targetUids = appContext?.let { resolveTargetGameUids(it, targetPackage) }.orEmpty()
            val rec = try {
                val cfgBuilder = AudioPlaybackCaptureConfiguration.Builder(proj)
                    .addMatchingUsage(AudioAttributes.USAGE_GAME)
                    .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                targetUids.forEach { cfgBuilder.addMatchingUid(it) }
                AudioRecord.Builder()
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(bufBytes)
                    .setAudioPlaybackCaptureConfig(cfgBuilder.build())
                    .build()
            } catch (e: Throwable) {
                rethrowIfFatal(e)
                Ln.w(
                    "FishingAudioCapture: init failed path=${AudioCaptureBackend.MEDIA_PROJECTION.wireName} " +
                        "targetPkg=$pkgTag uidCount=${targetUids.size} sampleRate=$SAMPLE_RATE_HZ " +
                        "channelMask=${AudioFormat.CHANNEL_IN_MONO} err=${describeCaptureThrowable(e)}",
                )
                null
            }
            if (rec != null && rec.state == AudioRecord.STATE_INITIALIZED) {
                return CaptureHandle(
                    record = rec,
                    backend = AudioCaptureBackend.MEDIA_PROJECTION,
                    targetPkgTag = pkgTag,
                    uidCount = targetUids.size,
                    channelMask = AudioFormat.CHANNEL_IN_MONO,
                    registerPolicyRc = null,
                    recordState = rec.state,
                )
            }
            if (rec != null) {
                Ln.w(
                    "FishingAudioCapture: uninitialized path=${AudioCaptureBackend.MEDIA_PROJECTION.wireName} " +
                        "targetPkg=$pkgTag uidCount=${targetUids.size} sampleRate=$SAMPLE_RATE_HZ " +
                        "channelMask=${AudioFormat.CHANNEL_IN_MONO} recordState=${rec.state}",
                )
                runCatching { rec.release() }
            }
        }

        // 2. Root / Shizuku 特权进程使用 AudioPolicy + ROUTE_FLAG_LOOP_BACK_RENDER 非独占旁路，
        //    保持扬声器/耳机正常出声；严禁回退到会静音外放的 MediaRecorder.AudioSource.REMOTE_SUBMIX。
        val uid = Process.myUid()
        val isPrivileged = (uid == 0 || uid == Process.SHELL_UID)
        if (isPrivileged) {
            val policyCap = createAudioPolicyLoopbackRenderCapture(fmt, pkgTag)
            if (policyCap != null) {
                return policyCap
            }
        }
        Ln.i(
            "FishingAudioCapture: fallback path=${AudioCaptureBackend.NONE.wireName} " +
                "targetPkg=$pkgTag projPresent=${proj != null} privileged=$isPrivileged " +
                "sampleRate=$SAMPLE_RATE_HZ channelMask=${AudioFormat.CHANNEL_IN_MONO}",
        )
        return null
    }

    /**
     * 动态解析目标游戏 UID（绝不硬编码数值 UID）：
     * - 若调用方传入活跃目标包名（如 AppWatchdog 锁定的自定义渠道/当前运行服），优先精确锁定该包 UID；
     * - 否则遍历官服 / B服 / 国际服包名，收集本机已安装游戏 UID，实现与音乐/视频 App 的音频隔离。
     */
    private fun resolveTargetGameUids(ctx: Context, preferredPackage: String?): List<Int> {
        val pm = ctx.packageManager ?: return emptyList()
        val preferred = GameServerPackageResolver.normalizePackageName(preferredPackage)
        if (preferred != null) {
            val preferredUid = runCatching {
                pm.getApplicationInfo(preferred, 0).uid
            }.getOrNull()
            if (preferredUid != null && preferredUid > 0) {
                return listOf(preferredUid)
            }
            Ln.w("FishingAudioCapture: preferred targetPkg=${sanitizeCaptureLogToken(preferred)} unresolved, fallback to known packages")
        }
        val uids = LinkedHashSet<Int>()
        for (pkg in KNOWN_GAME_PACKAGES) {
            val appUid = runCatching {
                pm.getApplicationInfo(pkg, 0).uid
            }.getOrNull()
            if (appUid != null && appUid > 0) {
                uids += appUid
            }
        }
        return uids.toList()
    }

    @SuppressLint("PrivateApi", "BlockedPrivateApi", "SoonBlockedPrivateApi")
    private fun createAudioPolicyLoopbackRenderCapture(
        fmt: AudioFormat,
        pkgTag: String,
    ): CaptureHandle? {
        var registeredAudioManager: AudioManager? = null
        var registeredPolicy: Any? = null
        var uidCount = 0
        var registerPolicyRc: Int? = null
        return try {
            val ctx: Context = FakeContext.get()
            val audioManager = ctx.getSystemService(AudioManager::class.java)
            if (audioManager == null) {
                Ln.w("FishingAudioCapture: init failed path=${AudioCaptureBackend.AUDIO_POLICY.wireName} reason=audio_manager_null targetPkg=$pkgTag")
                return null
            }
            val targetUids = resolveTargetGameUids(ctx, targetPackage)
            uidCount = targetUids.size

            val ruleCls = Class.forName("android.media.audiopolicy.AudioMixingRule")
            val ruleBuilderCls = Class.forName("android.media.audiopolicy.AudioMixingRule\$Builder")
            val mixCls = Class.forName("android.media.audiopolicy.AudioMix")
            val mixBuilderCls = Class.forName("android.media.audiopolicy.AudioMix\$Builder")
            val policyCls = Class.forName("android.media.audiopolicy.AudioPolicy")
            val policyBuilderCls = Class.forName("android.media.audiopolicy.AudioPolicy\$Builder")

            val ruleMatchUsage = ruleCls.getField("RULE_MATCH_ATTRIBUTE_USAGE").getInt(null)
            val routeLoopBack = mixCls.getField("ROUTE_FLAG_LOOP_BACK").getInt(null)
            val routeRender = mixCls.getField("ROUTE_FLAG_RENDER").getInt(null)
            // 必须同时包含 LOOP_BACK 与 RENDER，确保仅旁路复制而不截断系统外放。
            val routeLoopBackAndRender = routeLoopBack or routeRender

            val ruleBuilder = ruleBuilderCls.getConstructor().newInstance()
            val addRuleMethod = ruleBuilderCls.getMethod(
                "addRule",
                AudioAttributes::class.java,
                Int::class.javaPrimitiveType,
            )
            val gameAttrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_GAME)
                .build()
            val mediaAttrs = AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .build()
            addRuleMethod.invoke(ruleBuilder, gameAttrs, ruleMatchUsage)
            addRuleMethod.invoke(ruleBuilder, mediaAttrs, ruleMatchUsage)
            if (targetUids.isNotEmpty()) {
                val ruleMatchUid = ruleCls.getField("RULE_MATCH_UID").getInt(null)
                val addMixRuleMethod = ruleBuilderCls.getMethod(
                    "addMixRule",
                    Int::class.javaPrimitiveType,
                    Any::class.java,
                )
                for (gameUid in targetUids) {
                    addMixRuleMethod.invoke(ruleBuilder, ruleMatchUid, Integer.valueOf(gameUid))
                }
            }
            val rule = ruleBuilderCls.getMethod("build").invoke(ruleBuilder)
            if (rule == null) {
                Ln.w("FishingAudioCapture: init failed path=${AudioCaptureBackend.AUDIO_POLICY.wireName} reason=rule_build_null targetPkg=$pkgTag uidCount=$uidCount")
                return null
            }

            val mixBuilder = mixBuilderCls.getConstructor(ruleCls).newInstance(rule)
            mixBuilderCls.getMethod("setFormat", AudioFormat::class.java).invoke(mixBuilder, fmt)
            mixBuilderCls.getMethod("setRouteFlags", Int::class.javaPrimitiveType)
                .invoke(mixBuilder, routeLoopBackAndRender)
            val mix = mixBuilderCls.getMethod("build").invoke(mixBuilder)
            if (mix == null) {
                Ln.w("FishingAudioCapture: init failed path=${AudioCaptureBackend.AUDIO_POLICY.wireName} reason=mix_build_null targetPkg=$pkgTag uidCount=$uidCount")
                return null
            }

            val policyBuilder = policyBuilderCls.getConstructor(Context::class.java).newInstance(ctx)
            policyBuilderCls.getMethod("addMix", mixCls).invoke(policyBuilder, mix)
            val policy = policyBuilderCls.getMethod("build").invoke(policyBuilder)
            if (policy == null) {
                Ln.w("FishingAudioCapture: init failed path=${AudioCaptureBackend.AUDIO_POLICY.wireName} reason=policy_build_null targetPkg=$pkgTag uidCount=$uidCount")
                return null
            }

            val regResult = AudioManager::class.java
                .getMethod("registerAudioPolicy", policyCls)
                .invoke(audioManager, policy) as? Int
            registerPolicyRc = regResult
            if (regResult != 0) {
                Ln.w(
                    "FishingAudioCapture: register failed path=${AudioCaptureBackend.AUDIO_POLICY.wireName} " +
                        "targetPkg=$pkgTag uidCount=$uidCount sampleRate=$SAMPLE_RATE_HZ " +
                        "channelMask=${AudioFormat.CHANNEL_IN_MONO} registerPolicyRc=${regResult ?: "null"}",
                )
                return null
            }
            registeredAudioManager = audioManager
            registeredPolicy = policy

            val rec = policyCls.getMethod("createAudioRecordSink", mixCls)
                .invoke(policy, mix) as? AudioRecord
            if (rec == null || rec.state != AudioRecord.STATE_INITIALIZED) {
                Ln.w(
                    "FishingAudioCapture: sink uninitialized path=${AudioCaptureBackend.AUDIO_POLICY.wireName} " +
                        "targetPkg=$pkgTag uidCount=$uidCount sampleRate=$SAMPLE_RATE_HZ " +
                        "channelMask=${AudioFormat.CHANNEL_IN_MONO} registerPolicyRc=$regResult " +
                        "recordState=${rec?.state ?: -1}",
                )
                runCatching { rec?.release() }
                unregisterAudioPolicy(audioManager, policy)
                return null
            }
            CaptureHandle(
                record = rec,
                backend = AudioCaptureBackend.AUDIO_POLICY,
                targetPkgTag = pkgTag,
                uidCount = uidCount,
                channelMask = AudioFormat.CHANNEL_IN_MONO,
                registerPolicyRc = regResult,
                recordState = rec.state,
                onRelease = { unregisterAudioPolicy(audioManager, policy) },
            )
        } catch (e: Throwable) {
            rethrowIfFatal(e)
            Ln.w(
                "FishingAudioCapture: init exception path=${AudioCaptureBackend.AUDIO_POLICY.wireName} " +
                    "targetPkg=$pkgTag uidCount=$uidCount sampleRate=$SAMPLE_RATE_HZ " +
                    "channelMask=${AudioFormat.CHANNEL_IN_MONO} registerPolicyRc=${registerPolicyRc ?: "na"} " +
                    "err=${describeCaptureThrowable(e)}",
            )
            val am = registeredAudioManager
            val p = registeredPolicy
            if (am != null && p != null) {
                unregisterAudioPolicy(am, p)
            }
            null
        }
    }

    private fun unregisterAudioPolicy(audioManager: AudioManager, policy: Any) {
        val policyCls = policy.javaClass
        val asyncOk = try {
            AudioManager::class.java
                .getMethod("unregisterAudioPolicyAsync", policyCls)
                .invoke(audioManager, policy)
            true
        } catch (e: Throwable) {
            rethrowIfFatal(e)
            false
        }
        if (!asyncOk) {
            try {
                AudioManager::class.java
                    .getMethod("unregisterAudioPolicy", policyCls)
                    .invoke(audioManager, policy)
            } catch (e: Throwable) {
                rethrowIfFatal(e)
                Ln.w("FishingAudioCapture: unregisterAudioPolicy failed err=${describeCaptureThrowable(e)}")
            }
        }
    }

    companion object {
        private const val SAMPLE_RATE_HZ = 48000
        private const val CHUNK_SAMPLES = 960 // 20 ms @ 48 kHz
        private const val INITIAL_HEALTH_SUMMARY_MS = 5_000L
        private const val PERIODIC_SUMMARY_INTERVAL_MS = 60_000L
        private val KNOWN_GAME_PACKAGES = listOf(
            GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
            GameServerPackageResolver.BILIBILI_GAME_PACKAGE,
            GameServerPackageResolver.GLOBAL_GAME_PACKAGE,
        )

        private fun rethrowIfFatal(t: Throwable) {
            if (t is VirtualMachineError) throw t
        }
    }
}
