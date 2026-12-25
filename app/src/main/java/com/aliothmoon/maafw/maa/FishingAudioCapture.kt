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
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.config.GameServerPackageResolver
import com.aliothmoon.maafw.third.FakeContext
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 通用低开销、严格非独占旁路游戏音频采集器（供 C++ KnockDetector 检测钓鱼碰钩声，对齐上游 MaaPetit PR #964）：
 * - 无障碍/MediaProjection 场景使用 Android 10+ AudioPlaybackCaptureConfiguration 旁路复制游戏内音频；
 * - Root/Shizuku 特权进程场景使用 Android 10+ AudioPolicy + AudioMix (ROUTE_FLAG_LOOP_BACK | ROUTE_FLAG_RENDER)
 *   非独占旁路混音，严禁使用会劫持并静音系统外放的 REMOTE_SUBMIX；
 * - 动态通过 PackageManager 解析目标游戏 UID（支持官服 / B服 / 国际服及自定义包名），
 *   仅匹配游戏自身音频流，避免同设备播放音乐或视频干扰碰钩声检测；
 * - 任一权限缺失、设备静音或 ROM 不支持时均静默降级为纯视觉等咬钩，绝不影响系统音频、不崩溃或阻塞任务。
 */
internal class FishingAudioCapture(
    private val lib: PetitInProcAgentLibrary,
    private val appContext: Context? = null,
    private val targetPackage: String? = null,
) : AutoCloseable {
    private class CaptureHandle(
        val record: AudioRecord,
        private val onRelease: (() -> Unit)? = null,
    ) {
        private val released = AtomicBoolean(false)

        fun stopRecord() {
            runCatching { record.stop() }
        }

        fun release() {
            if (!released.compareAndSet(false, true)) return
            runCatching { record.stop() }
            runCatching { record.release() }
            onRelease?.let { runCatching(it) }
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
            var activeSignaled = false
            try {
                cap.record.startRecording()
                val feedRateHz = cap.record.sampleRate.takeIf { it in 8000..192000 } ?: SAMPLE_RATE_HZ
                runCatching { lib.petit_agent_inproc_set_audio_active(1) }
                activeSignaled = true
                while (running.get()) {
                    val read = cap.record.read(chunk, 0, chunk.size)
                    if (read > 0) {
                        runCatching {
                            lib.petit_agent_inproc_feed_audio_pcm16(chunk, read, feedRateHz)
                        }
                    } else if (read < 0) {
                        break
                    }
                }
            } catch (_: Throwable) {
                // 采集异常时静默降级纯视觉，不干扰主任务与系统音频。
            } finally {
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
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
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

        // 1. 优先尝试 MediaProjection AudioPlaybackCapture（Android 10+，原生非独占旁路）
        val proj: MediaProjection? = runCatching {
            ScreenCaptureSession.activeMediaProjection()
        }.getOrNull()
        if (proj != null) {
            val targetUids = appContext?.let { resolveTargetGameUids(it, targetPackage) }.orEmpty()
            val rec = runCatching {
                val cfgBuilder = AudioPlaybackCaptureConfiguration.Builder(proj)
                    .addMatchingUsage(AudioAttributes.USAGE_GAME)
                    .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                targetUids.forEach { cfgBuilder.addMatchingUid(it) }
                AudioRecord.Builder()
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(bufBytes)
                    .setAudioPlaybackCaptureConfig(cfgBuilder.build())
                    .build()
            }.getOrNull()
            if (rec != null && rec.state == AudioRecord.STATE_INITIALIZED) {
                return CaptureHandle(record = rec)
            }
            runCatching { rec?.release() }
        }

        // 2. Root / Shizuku 特权进程使用 AudioPolicy + ROUTE_FLAG_LOOP_BACK_RENDER 非独占旁路，
        //    保持扬声器/耳机正常出声；严禁回退到会静音外放的 MediaRecorder.AudioSource.REMOTE_SUBMIX。
        val uid = Process.myUid()
        if (uid == 0 || uid == Process.SHELL_UID) {
            return createAudioPolicyLoopbackRenderCapture(fmt)
        }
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
    private fun createAudioPolicyLoopbackRenderCapture(fmt: AudioFormat): CaptureHandle? {
        var registeredAudioManager: AudioManager? = null
        var registeredPolicy: Any? = null
        return try {
            val ctx: Context = FakeContext.get()
            val audioManager = ctx.getSystemService(AudioManager::class.java) ?: return null
            val targetUids = resolveTargetGameUids(ctx, targetPackage)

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
            val rule = ruleBuilderCls.getMethod("build").invoke(ruleBuilder) ?: return null

            val mixBuilder = mixBuilderCls.getConstructor(ruleCls).newInstance(rule)
            mixBuilderCls.getMethod("setFormat", AudioFormat::class.java).invoke(mixBuilder, fmt)
            mixBuilderCls.getMethod("setRouteFlags", Int::class.javaPrimitiveType)
                .invoke(mixBuilder, routeLoopBackAndRender)
            val mix = mixBuilderCls.getMethod("build").invoke(mixBuilder) ?: return null

            val policyBuilder = policyBuilderCls.getConstructor(Context::class.java).newInstance(ctx)
            policyBuilderCls.getMethod("addMix", mixCls).invoke(policyBuilder, mix)
            val policy = policyBuilderCls.getMethod("build").invoke(policyBuilder) ?: return null

            val regResult = AudioManager::class.java
                .getMethod("registerAudioPolicy", policyCls)
                .invoke(audioManager, policy) as? Int
            if (regResult != 0) {
                return null
            }
            registeredAudioManager = audioManager
            registeredPolicy = policy

            val rec = policyCls.getMethod("createAudioRecordSink", mixCls)
                .invoke(policy, mix) as? AudioRecord
            if (rec == null || rec.state != AudioRecord.STATE_INITIALIZED) {
                runCatching { rec?.release() }
                unregisterAudioPolicy(audioManager, policy)
                return null
            }
            CaptureHandle(
                record = rec,
                onRelease = { unregisterAudioPolicy(audioManager, policy) },
            )
        } catch (_: Throwable) {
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
        val asyncOk = runCatching {
            AudioManager::class.java
                .getMethod("unregisterAudioPolicyAsync", policyCls)
                .invoke(audioManager, policy)
            true
        }.getOrDefault(false)
        if (!asyncOk) {
            runCatching {
                AudioManager::class.java
                    .getMethod("unregisterAudioPolicy", policyCls)
                    .invoke(audioManager, policy)
            }
        }
    }

    companion object {
        private const val SAMPLE_RATE_HZ = 48000
        private const val CHUNK_SAMPLES = 960 // 20 ms @ 48 kHz
        private val KNOWN_GAME_PACKAGES = listOf(
            GameServerPackageResolver.OFFICIAL_GAME_PACKAGE,
            GameServerPackageResolver.BILIBILI_GAME_PACKAGE,
            GameServerPackageResolver.GLOBAL_GAME_PACKAGE,
        )
    }
}
