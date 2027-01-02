package com.aliothmoon.maafw.music

import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.sin
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.decodeFromString
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class BuguSheetAndTranscribeTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    // ---- 1. 布谷小调 / 7 音阶简谱解析 ----

    @Test
    fun `parseBuguSheet supports keys, degrees, bars, rests, sustains, subdivisions, and chords`() {
        val parsed = BuguSheetParser.parse(
            sheet = "A 2 | [S--L] 0 (AD) - | 1+3+5",
            bpm = 120.0,
        )
        assertEquals(7.0, parsed.totalBeats, 1e-6)
        assertEquals(3.5, parsed.durationSeconds, 1e-6)
        assertEquals(2, parsed.chordCount)

        // A(60), 2->S(62), S(62,0.75beat), L(71,0.25beat), (A=60,D=64) sustained 2 beats, 1+3+5 (60,64,67)
        assertEquals(9, parsed.notes.size)
        assertEquals(60, parsed.notes[0].midi)
        assertEquals(0.0, parsed.notes[0].start, 1e-6)
        assertEquals(0.5, parsed.notes[0].end, 1e-6)

        assertEquals(62, parsed.notes[1].midi)
        // [S--L] 在第 2 拍（t=1.0s）：S 占 3/4 拍 = 0.375s，L 占 1/4 拍 = 0.125s
        assertEquals(62, parsed.notes[2].midi)
        assertEquals(1.0, parsed.notes[2].start, 1e-6)
        assertEquals(1.375, parsed.notes[2].end, 1e-6)
        assertEquals(71, parsed.notes[3].midi)
        assertEquals(1.375, parsed.notes[3].start, 1e-6)
        assertEquals(1.5, parsed.notes[3].end, 1e-6)

        // 第 3 拍为休止 0；第 4~5 拍为 (AD) -，同时起音于 2.0s，持续 2 拍 = 1.0s
        assertEquals(60, parsed.notes[4].midi)
        assertEquals(64, parsed.notes[5].midi)
        assertEquals(2.0, parsed.notes[4].start, 1e-6)
        assertEquals(3.0, parsed.notes[4].end, 1e-6)
        assertEquals(2.0, parsed.notes[5].start, 1e-6)
        assertEquals(3.0, parsed.notes[5].end, 1e-6)

        // 第 6 拍为 1+3+5 三和弦
        assertEquals(listOf(60, 64, 67), parsed.notes.subList(6, 9).map { it.midi })
    }

    @Test
    fun `parseBuguSheet enforces 100k char cap, 30k note cap, and syntax validation`() {
        val tooLongText = "A ".repeat(50_001)
        assertSheetError(BuguSheetErrorCode.TOO_LONG) {
            BuguSheetParser.parse(tooLongText, 120.0)
        }

        val tooManyNotes = "A".repeat(30_001)
        assertSheetError(BuguSheetErrorCode.TOO_LONG) {
            BuguSheetParser.parse(tooManyNotes, 120.0)
        }

        assertSheetError(BuguSheetErrorCode.EMPTY) {
            BuguSheetParser.parse("  | 0 - | ", 120.0)
        }
        assertSheetError(BuguSheetErrorCode.INVALID) {
            BuguSheetParser.parse("[ASDF", 120.0)
        }
        assertSheetError(BuguSheetErrorCode.INVALID) {
            BuguSheetParser.parse("A Z D", 120.0)
        }
        assertSheetError(BuguSheetErrorCode.INVALID) {
            BuguSheetParser.parse("A S D", 0.0)
        }
        assertSheetError(BuguSheetErrorCode.INVALID) {
            BuguSheetParser.parse("A S D", 401.0)
        }
    }

    // ---- 2. 七音阶地砖映射与 PetitMusicPlay 时间轴载荷 ----

    @Test
    fun `tile mapping and timeline builder emit valid PetitMusicPlay payload`() {
        val parsed = BuguSheetParser.parse("A S D F J K L", 120.0)
        val seq = TileSequenceMapper.buildTileSequence(parsed.notes, anchorMidi = 60)
        assertNotNull(seq)
        assertEquals(60, seq!!.anchorMidi)
        assertEquals(7, seq.totalSteps)
        assertEquals(0, seq.foldedCount)
        assertEquals(0, seq.snappedCount)

        val plan = MusicTimelineBuilder.buildFromTileSequence(
            sequence = seq,
            bpm = 120,
            instrument = MusicInstrument.RECORDER,
            leadInMs = 1500,
        )
        assertTrue(plan.isPlayable)
        assertEquals(7, plan.payload.keys.size)
        assertEquals(listOf("A", "S", "D", "F", "J", "K", "L"), plan.payload.keys.map { it.key })

        val json = plan.toPlanJson()
        val decoded = AppJson.Lenient.decodeFromString<MusicPlayTimelinePayload>(json)
        assertEquals(120, decoded.bpm)
        assertEquals("recorder", decoded.instrument)
        assertEquals(1500, decoded.leadInMs)
        assertEquals(7, decoded.keys.size)
        assertTrue(json.contains("\"t_ms\""))
        assertTrue(json.contains("\"hold_ms\""))
    }

    // ---- 3. SMF MIDI 解析与主旋律轨推荐 ----

    @Test
    fun `parseMidi parses multi-track SMF1 with tempo change and skips channel 10 percussion`() {
        val midiBytes = buildTestMidiFormat1()
        val result = MidiAndAudioTranscriber.parseMidi(midiBytes)

        assertEquals(2, result.trackCount)
        assertEquals(2, result.parts.size)
        // 轨 1 为打击乐 Ch10，轨 2 为旋律 Ch1，推荐主旋律应自动选中轨 2
        assertEquals(1, result.recommendedLeadIndex)
        assertEquals(1, result.selectedPartIndex)
        assertEquals(120, result.tempoBpm)
        assertEquals(listOf(60, 62, 64, 67), result.leadNotes.map { it.midi })
        assertTrue(result.sheetText.isNotBlank())
        // 480 PPQ at 120 BPM -> 0.5s per quarter note
        assertEquals(0.0, result.leadNotes[0].start, 0.01)
        assertEquals(0.5, result.leadNotes[1].start, 0.01)
        assertEquals(1.0, result.leadNotes[2].start, 0.01)
    }

    @Test
    fun `parseMidi rejects malformed headers and unsupported SMPTE division`() {
        try {
            MidiAndAudioTranscriber.parseMidi("NOT_A_MIDI_FILE_12345".toByteArray())
            fail("Expected MidiImportException")
        } catch (e: MidiImportException) {
            assertEquals(MidiImportErrorCode.INVALID, e.code)
        }

        // SMPTE division bit 0x8000 set
        val smpteHeader = byteArrayOf(
            'M'.code.toByte(), 'T'.code.toByte(), 'h'.code.toByte(), 'd'.code.toByte(),
            0, 0, 0, 6,
            0, 0, // format 0
            0, 1, // 1 track
            0x80.toByte(), 0x18, // SMPTE division
        )
        try {
            MidiAndAudioTranscriber.parseMidi(smpteHeader)
            fail("Expected MidiImportException")
        } catch (e: MidiImportException) {
            assertEquals(MidiImportErrorCode.UNSUPPORTED, e.code)
        }
    }

    @Test
    fun `parseMidi rejects 32-bit signed integer overflow track and header lengths`() {
        // 畸形 MTrk 长度 0x7FFFFFE0：若使用 32 位 Int 加法会溢出回绕为负数绕过 bytes.size 边界校验
        val overflowTrackMidi = byteArrayOf(
            'M'.code.toByte(), 'T'.code.toByte(), 'h'.code.toByte(), 'd'.code.toByte(),
            0x00, 0x00, 0x00, 0x06,
            0x00, 0x00, // format 0
            0x00, 0x01, // 1 track
            0x01, 0xE0.toByte(), // 480 PPQ
            'M'.code.toByte(), 'T'.code.toByte(), 'r'.code.toByte(), 'k'.code.toByte(),
            0x7F, 0xFF.toByte(), 0xFF.toByte(), 0xE0.toByte(), // 0x7FFFFFE0
            0x00, 0xFF.toByte(), 0x2F, 0x00,
        )
        try {
            MidiAndAudioTranscriber.parseMidi(overflowTrackMidi)
            fail("Expected MidiImportException for 0x7FFFFFE0 track length")
        } catch (e: MidiImportException) {
            assertEquals(MidiImportErrorCode.INVALID, e.code)
        }

        // 畸形 MThd 长度 0x7FFFFFE0 同样必须被 Long 边界校验拦截
        val overflowHeaderMidi = byteArrayOf(
            'M'.code.toByte(), 'T'.code.toByte(), 'h'.code.toByte(), 'd'.code.toByte(),
            0x7F, 0xFF.toByte(), 0xFF.toByte(), 0xE0.toByte(),
            0x00, 0x00, 0x00, 0x01, 0x01, 0xE0.toByte(),
        )
        try {
            MidiAndAudioTranscriber.parseMidi(overflowHeaderMidi)
            fail("Expected MidiImportException for 0x7FFFFFE0 header length")
        } catch (e: MidiImportException) {
            assertEquals(MidiImportErrorCode.INVALID, e.code)
        }

        // 无符号高位 0xFFFFFFFF 轨道长度必须明确抛 INVALID
        val unsignedMaxTrackMidi = byteArrayOf(
            'M'.code.toByte(), 'T'.code.toByte(), 'h'.code.toByte(), 'd'.code.toByte(),
            0x00, 0x00, 0x00, 0x06,
            0x00, 0x00, 0x00, 0x01, 0x01, 0xE0.toByte(),
            'M'.code.toByte(), 'T'.code.toByte(), 'r'.code.toByte(), 'k'.code.toByte(),
            0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
            0x00, 0xFF.toByte(), 0x2F, 0x00,
        )
        try {
            MidiAndAudioTranscriber.parseMidi(unsignedMaxTrackMidi)
            fail("Expected MidiImportException for 0xFFFFFFFF track length")
        } catch (e: MidiImportException) {
            assertEquals(MidiImportErrorCode.INVALID, e.code)
        }
    }

    // ---- 4. 16-bit PCM WAV 基频 F0 自相关扒谱 ----

    @Test
    fun `transcribeWav recovers C-D-E-F-G melody from 16-bit PCM WAV and quantizes to 7-scale`() {
        val sampleRate = 16_000
        val expectedMidis = listOf(60, 62, 64, 65, 67) // C4 D4 E4 F4 G4
        val wavBytes = synthesizeMelodyWav(expectedMidis, noteSeconds = 0.35, gapSeconds = 0.05, sampleRate = sampleRate)

        val result = MidiAndAudioTranscriber.transcribeWav(wavBytes)
        assertEquals(sampleRate, result.sampleRate)
        assertEquals(expectedMidis.size, result.notes.size)
        for (i in expectedMidis.indices) {
            assertTrue(
                "Note $i expected MIDI ${expectedMidis[i]} got ${result.notes[i].midi}",
                abs(result.notes[i].midi - expectedMidis[i]) <= 1,
            )
        }
        val mappedKeys = result.tileSequence.steps.mapNotNull { it.tiles.firstOrNull()?.key }
        assertEquals(listOf("A", "S", "D", "F", "J"), mappedKeys)
        assertTrue(result.sheetText.isNotBlank())
    }

    @Test
    fun `decodeWavPcm16 rejects invalid header and non-16-bit format`() {
        try {
            MidiAndAudioTranscriber.decodeWavPcm16(ByteArray(20))
            fail("Expected WavTranscribeException")
        } catch (e: WavTranscribeException) {
            assertEquals(WavTranscribeErrorCode.INVALID_WAV, e.code)
        }

        // 构造一个 8-bit PCM WAV 头，应当报 UNSUPPORTED_FORMAT
        val validWav = MidiAndAudioTranscriber.encodeWavPcm16(FloatArray(1600), 16_000)
        validWav[34] = 8 // bitsPerSample = 8
        try {
            MidiAndAudioTranscriber.decodeWavPcm16(validWav)
            fail("Expected WavTranscribeException")
        } catch (e: WavTranscribeException) {
            assertEquals(WavTranscribeErrorCode.UNSUPPORTED_FORMAT, e.code)
        }
    }

    // ---- 5. 布谷小调曲库离线解析、按需请求与过期缓存兜底 ----

    @Test
    fun `BuguLibraryClient parses offline catalog, respects zero cold-start, and falls back to stale cache`() =
        runBlocking {
            val catalogJson = """
                {
                  "generated_at": "2026-06-01T00:00:00Z",
                  "songs": [
                    {"id": "s1", "title": "Star Lullaby", "bpm": 110, "sheet": "A S D F", "instrument": "recorder", "difficulty": 1, "tags": ["calm"]},
                    {"id": "bad", "title": "Broken", "bpm": 999, "sheet": "A", "instrument": "recorder"},
                    {"id": "s2", "title": "Campfire", "bpm": 96, "sheet": "A J K F", "instrument": "guitar", "difficulty": 2}
                  ]
                }
            """.trimIndent()

            // 纯离线目录解析：跳过坏条目，保留合法曲目
            val parsed = BuguLibraryClient.parseBuguCatalogJson(catalogJson)
            assertEquals(2, parsed.songs.size)
            assertEquals("2026-06-01T00:00:00Z", parsed.generatedAt)

            var nowMs = 1_000_000L
            val httpCalls = AtomicInteger(0)
            var failNetwork = false
            val okHttp = OkHttpClient.Builder()
                .addInterceptor(
                    Interceptor { chain ->
                        httpCalls.incrementAndGet()
                        if (failNetwork) {
                            throw IOException("Simulated offline network")
                        }
                        Response.Builder()
                            .request(chain.request())
                            .protocol(Protocol.HTTP_1_1)
                            .code(200)
                            .message("OK")
                            .body(catalogJson.toResponseBody("application/json; charset=utf-8".toMediaType()))
                            .build()
                    },
                )
                .build()

            val cacheDir = tempFolder.newFolder("bugu_cache")
            val client = BuguLibraryClient(
                httpClientHelper = HttpClientHelper(okHttp),
                cacheDir = cacheDir,
                catalogUrls = listOf("https://bugu-tunes.yixiaojiu.top/songs.json"),
                cacheTtlMs = 60_000L,
                clockMillis = { nowMs },
                ioDispatcher = Dispatchers.Unconfined,
            )

            // 1. 构造与离线读盘绝不触发网络
            assertNull(client.loadCachedOnly())
            assertEquals(0, httpCalls.get())

            // 2. 首次按需拉取命中网络并写入磁盘缓存
            val first = client.fetchCatalog(forceRefresh = false)
            assertTrue(first is BuguCatalogFetchOutcome.Success)
            val firstResult = (first as BuguCatalogFetchOutcome.Success).result
            assertEquals(BuguCatalogSource.NETWORK, firstResult.source)
            assertEquals(2, firstResult.catalog.songs.size)
            assertEquals(1, httpCalls.get())

            // 3. TTL 有效期内再次加载直接命中本地缓存，零新增网络请求
            nowMs += 30_000L
            val cachedHit = client.fetchCatalog(forceRefresh = false)
            assertTrue(cachedHit is BuguCatalogFetchOutcome.Success)
            assertEquals(BuguCatalogSource.CACHE_FRESH, (cachedHit as BuguCatalogFetchOutcome.Success).result.source)
            assertEquals(1, httpCalls.get())

            // 4. 缓存过期且网络故障时优雅回退至旧缓存，并显式透出 fallbackError
            nowMs += 120_000L
            failNetwork = true
            val staleFallback = client.fetchCatalog(forceRefresh = false)
            assertTrue(staleFallback is BuguCatalogFetchOutcome.Success)
            val staleRes = (staleFallback as BuguCatalogFetchOutcome.Success).result
            assertEquals(BuguCatalogSource.CACHE_STALE_FALLBACK, staleRes.source)
            assertEquals(BuguLibraryErrorCode.REQUEST_FAILED, staleRes.fallbackError)
            assertEquals(2, staleRes.catalog.songs.size)
            assertEquals(2, httpCalls.get())
        }

    // ---- 6. 离线合成器渲染与 JVM 无 AudioTrack 优雅降级 ----

    @Test
    fun `MusicSynthPlayer renders all timbres and handles JVM headless AudioTrack gracefully`() {
        val payload = MusicPlayTimelinePayload(
            bpm = 120,
            instrument = MusicInstrument.RECORDER.id,
            leadInMs = 0,
            keys = listOf(
                MusicPlayKeyEvent(tMs = 0, key = "A", holdMs = 150),
                MusicPlayKeyEvent(tMs = 200, key = "J", holdMs = 150),
            ),
        )
        for (timbre in SynthTimbre.entries) {
            val pcm = MusicPcmSynthesizer.renderTimelinePcm16(payload, timbre = timbre, sampleRate = 16_000)
            assertTrue("Timbre $timbre should produce non-empty PCM", pcm.isNotEmpty())
            val peak = pcm.maxOf { abs(it.toInt()) }
            assertTrue("Timbre $timbre should produce audible signal, peak=$peak", peak > 200)
        }

        // 在 JVM 单测环境中默认 AndroidAudioTrackSink 不应崩溃
        val jvmPlayer = MusicSynthPlayer(
            ioDispatcher = Dispatchers.Unconfined,
            defaultDispatcher = Dispatchers.Unconfined,
        )
        jvmPlayer.play(payload, SynthTimbre.SINE)
        assertFalse(jvmPlayer.state.value.isPlaying)
        jvmPlayer.release()

        // 注入 Fake AudioOutputSink 验证进度上报、seek 与 stop 行为
        var lastPlayedFrames = 0
        val fakeSink = object : AudioOutputSink {
            override fun isAvailable(): Boolean = true
            override fun playPcm16(
                samples: ShortArray,
                sampleRate: Int,
                startFrame: Int,
                onProgress: (playedFrame: Int, totalFrames: Int) -> Unit,
                isCancelled: () -> Boolean,
            ) {
                val mid = (startFrame + samples.size) / 2
                onProgress(mid, samples.size)
                if (!isCancelled()) {
                    lastPlayedFrames = samples.size
                    onProgress(samples.size, samples.size)
                }
            }
        }
        val fakePlayer = MusicSynthPlayer(
            sink = fakeSink,
            ioDispatcher = Dispatchers.Unconfined,
            defaultDispatcher = Dispatchers.Unconfined,
            sampleRate = 16_000,
        )
        fakePlayer.play(payload, SynthTimbre.RECORDER)
        assertTrue(lastPlayedFrames > 0)
        assertEquals(fakePlayer.state.value.durationMs, fakePlayer.state.value.positionMs)
        fakePlayer.seekTo(100)
        assertEquals(100, fakePlayer.state.value.positionMs)
        fakePlayer.stop()
        assertEquals(0, fakePlayer.state.value.positionMs)
        fakePlayer.release()
    }

    @Test
    fun `MusicSynthPlayer isolates playback generations, interrupts sink, and prevents concurrent overlap`() {
        val defaultExec = Executors.newFixedThreadPool(2)
        val ioExec = Executors.newFixedThreadPool(2)
        val defaultDispatcher = defaultExec.asCoroutineDispatcher()
        val ioDispatcher = ioExec.asCoroutineDispatcher()

        try {
            val payload = MusicPlayTimelinePayload(
                bpm = 120,
                instrument = MusicInstrument.RECORDER.id,
                leadInMs = 0,
                keys = List(16) { idx ->
                    MusicPlayKeyEvent(tMs = idx * 120, key = MusicKey.ORDERED[idx % 7].symbol.toString(), holdMs = 100)
                },
            )
            val firstStreamEntered = CountDownLatch(1)
            val firstStreamInterrupted = CountDownLatch(1)
            val finalStreamDone = CountDownLatch(1)
            val activeStreams = AtomicInteger(0)
            val maxConcurrentStreams = AtomicInteger(0)
            val interruptCalls = AtomicInteger(0)
            val completedStartFrames = CopyOnWriteArrayList<Int>()
            val firstCallFlag = AtomicBoolean(true)

            val fakeSink = object : AudioOutputSink {
                override fun isAvailable(): Boolean = true

                override fun interrupt() {
                    interruptCalls.incrementAndGet()
                    firstStreamInterrupted.countDown()
                }

                override fun playPcm16(
                    samples: ShortArray,
                    sampleRate: Int,
                    startFrame: Int,
                    onProgress: (playedFrame: Int, totalFrames: Int) -> Unit,
                    isCancelled: () -> Boolean,
                ) {
                    val concurrent = activeStreams.incrementAndGet()
                    maxConcurrentStreams.accumulateAndGet(concurrent, ::maxOf)
                    try {
                        if (firstCallFlag.compareAndSet(true, false)) {
                            firstStreamEntered.countDown()
                            // 模拟阻塞写入，直到被 seek/stop 主动打断
                            assertTrue(firstStreamInterrupted.await(5, TimeUnit.SECONDS))
                            // 故意在取消后发送陈旧进度，验证代际校验能完全屏蔽旧回写
                            onProgress(1, samples.size)
                            return
                        }
                        if (isCancelled()) return
                        onProgress(startFrame.coerceAtLeast(1), samples.size)
                        if (!isCancelled()) {
                            completedStartFrames.add(startFrame)
                            onProgress(samples.size, samples.size)
                            finalStreamDone.countDown()
                        }
                    } finally {
                        activeStreams.decrementAndGet()
                    }
                }
            }

            val player = MusicSynthPlayer(
                sink = fakeSink,
                ioDispatcher = ioDispatcher,
                defaultDispatcher = defaultDispatcher,
                sampleRate = 16_000,
            )
            try {
                player.play(payload, SynthTimbre.RECORDER, startOffsetMs = 0)
                assertTrue("First stream should start", firstStreamEntered.await(5, TimeUnit.SECONDS))

                // 模拟快拖进度条/连点，触发多次跨代际切换
                player.seekTo(200)
                player.seekTo(450)
                player.seekTo(900)
                player.seekTo(1200)

                assertTrue("Latest generation should finish playback", finalStreamDone.await(5, TimeUnit.SECONDS))
                // 等待尾声状态更新收敛
                val deadline = System.currentTimeMillis() + 3_000L
                while (player.state.value.isPlaying && System.currentTimeMillis() < deadline) {
                    Thread.sleep(10)
                }

                assertEquals("AudioOutputSink must never run concurrently", 1, maxConcurrentStreams.get())
                assertTrue("interrupt() must be called on seek/stop", interruptCalls.get() >= 1)
                assertFalse("Player should reach completed state", player.state.value.isPlaying)
                assertEquals(player.state.value.durationMs, player.state.value.positionMs)
                assertNull(player.state.value.errorCode)
                assertTrue("At least one generation should complete", completedStartFrames.isNotEmpty())
                val expectedFinalStartFrame = (1200L * 16_000L / 1000L).toInt()
                assertEquals(expectedFinalStartFrame, completedStartFrames.last())
            } finally {
                player.release()
            }
        } finally {
            defaultExec.shutdownNow()
            ioExec.shutdownNow()
        }
    }

    @Test
    fun `MusicSynthPlayer offloads PCM synthesis to defaultDispatcher and aborts cancelled render`() {
        val ioThreadRef = AtomicReference<Thread>()
        val defaultExec = Executors.newSingleThreadExecutor { r -> Thread(r, "test-synth-default") }
        val ioExec = Executors.newSingleThreadExecutor { r ->
            Thread(r, "test-synth-io").also { ioThreadRef.set(it) }
        }
        val defaultDispatcher = defaultExec.asCoroutineDispatcher()
        val ioDispatcher = ioExec.asCoroutineDispatcher()

        try {
            val payload = MusicPlayTimelinePayload(
                bpm = 120,
                instrument = MusicInstrument.GUITAR.id,
                leadInMs = 0,
                keys = List(24) { idx ->
                    MusicPlayKeyEvent(tMs = idx * 250, key = MusicKey.ORDERED[idx % 7].symbol.toString(), holdMs = 200)
                },
            )

            // 1. 验证 renderTimelinePcm16 渲染循环能及时响应取消并返回空数组
            val cancelChecks = AtomicInteger(0)
            val aborted = MusicPcmSynthesizer.renderTimelinePcm16(
                payload = payload,
                timbre = SynthTimbre.GUITAR,
                sampleRate = 22_050,
                isCancelled = { cancelChecks.incrementAndGet() >= 5 },
            )
            assertTrue("Cancelled PCM synthesis must return empty array", aborted.isEmpty())
            assertTrue("Render loop should poll cancellation promptly", cancelChecks.get() in 5..10)

            // 2. 验证 play() 不在调用线程同步合成：先占住 defaultExec，play() 必须立即返回
            val gateEntered = CountDownLatch(1)
            val releaseGate = CountDownLatch(1)
            defaultExec.submit {
                gateEntered.countDown()
                releaseGate.await(5, TimeUnit.SECONDS)
            }
            assertTrue(gateEntered.await(5, TimeUnit.SECONDS))

            val sinkThread = AtomicReference<Thread>()
            val sinkFinished = CountDownLatch(1)
            val fakeSink = object : AudioOutputSink {
                override fun isAvailable(): Boolean = true
                override fun playPcm16(
                    samples: ShortArray,
                    sampleRate: Int,
                    startFrame: Int,
                    onProgress: (playedFrame: Int, totalFrames: Int) -> Unit,
                    isCancelled: () -> Boolean,
                ) {
                    sinkThread.set(Thread.currentThread())
                    assertTrue(samples.isNotEmpty())
                    onProgress(samples.size, samples.size)
                    sinkFinished.countDown()
                }
            }

            val player = MusicSynthPlayer(
                sink = fakeSink,
                ioDispatcher = ioDispatcher,
                defaultDispatcher = defaultDispatcher,
                sampleRate = 16_000,
            )
            try {
                player.play(payload, SynthTimbre.GUITAR)
                // 若在主/调用线程同步合成，此处不会立刻进入 playing 且会拖慢调用；被挡住的 defaultExec 放行前 sink 尚未执行
                assertTrue(player.state.value.isPlaying)
                assertNull(sinkThread.get())

                releaseGate.countDown()
                assertTrue("Playback should finish on ioDispatcher", sinkFinished.await(5, TimeUnit.SECONDS))
                assertEquals(ioThreadRef.get(), sinkThread.get())
            } finally {
                player.release()
            }
        } finally {
            defaultExec.shutdownNow()
            ioExec.shutdownNow()
        }
    }

    // ---- 7. 曲谱与七音阶地砖模板持久化 ----

    @Test
    fun `MusicTemplateStore persists, reloads, renames, updates anchor, and deletes templates`() {
        val dir = tempFolder.newFolder("music_templates")
        var clockMs = 5_000L
        val store = MusicTemplateStore(storageDir = dir, clock = { clockMs })

        val t1 = store.createFromSheet(
            rawName = "Forest Song",
            sheet = "A S D F | J - 0 0",
            bpm = 112,
            instrument = MusicInstrument.RECORDER,
        ).getOrThrow()
        assertEquals("Forest Song", t1.name)
        assertEquals(listOf("A", "S", "D", "F", "J"), t1.tileKeys)

        // 重名自动递增序号
        clockMs += 100L
        val t2 = store.createFromSheet(
            rawName = "Forest Song",
            sheet = "1 2 3 5",
            bpm = 100,
            instrument = MusicInstrument.GUITAR,
        ).getOrThrow()
        assertEquals("Forest Song (2)", t2.name)

        // 重新构造 Store 验证磁盘持久化
        val reloadedStore = MusicTemplateStore(storageDir = dir, clock = { clockMs })
        val loaded = reloadedStore.loadAll()
        assertEquals(2, loaded.size)

        // 重命名与主音切换
        val renamed = reloadedStore.renameTemplate(t1.id, "Forest Revised").getOrThrow()
        assertTrue(renamed.any { it.id == t1.id && it.name == "Forest Revised" })
        val anchored = reloadedStore.updateAnchor(t1.id, 62).getOrThrow()
        assertEquals(62, anchored.first { it.id == t1.id }.anchorMidi)

        // 删除
        val afterDelete = reloadedStore.deleteTemplate(t2.id).getOrThrow()
        assertEquals(1, afterDelete.size)
        assertEquals(t1.id, afterDelete.first().id)

        // 损坏主文件时 `.bak` 应自动恢复至 delete 前的上一代完好快照，绝不因主文件损坏丢空全部模板
        File(dir, MusicTemplateStore.FILE_NAME).writeText("{corrupted json")
        val recovered = MusicTemplateStore(storageDir = dir, clock = { clockMs }).loadAll()
        assertEquals(2, recovered.size)
        assertTrue(recovered.any { it.id == t1.id && it.name == "Forest Revised" && it.anchorMidi == 62 })
        assertTrue(recovered.any { it.id == t2.id })
    }

    // ---- Helpers ----

    private fun assertSheetError(expected: BuguSheetErrorCode, block: () -> Unit) {
        try {
            block()
            fail("Expected BuguSheetException($expected)")
        } catch (e: BuguSheetException) {
            assertEquals(expected, e.code)
        }
    }

    private fun synthesizeMelodyWav(
        midis: List<Int>,
        noteSeconds: Double,
        gapSeconds: Double,
        sampleRate: Int,
    ): ByteArray {
        val noteSamples = (noteSeconds * sampleRate).toInt()
        val gapSamples = (gapSeconds * sampleRate).toInt()
        val total = midis.size * (noteSamples + gapSamples)
        val pcm = FloatArray(total)
        var cursor = 0
        for (midi in midis) {
            val freq = TileSequenceMapper.midiToFrequency(midi.toDouble())
            for (i in 0 until noteSamples) {
                val t = i.toDouble() / sampleRate.toDouble()
                val fadeIn = (i / (sampleRate * 0.015)).coerceAtMost(1.0)
                val fadeOut = ((noteSamples - i) / (sampleRate * 0.015)).coerceAtMost(1.0)
                val env = minOf(fadeIn, fadeOut)
                // 基频 + 适量二/三次谐波，贴近真实乐器木笛频谱
                val s = (0.72 * sin(2.0 * PI * freq * t) +
                    0.18 * sin(2.0 * PI * 2.0 * freq * t) +
                    0.08 * sin(2.0 * PI * 3.0 * freq * t)) * env
                pcm[cursor + i] = s.toFloat()
            }
            cursor += noteSamples + gapSamples
        }
        return MidiAndAudioTranscriber.encodeWavPcm16(pcm, sampleRate)
    }

    private fun buildTestMidiFormat1(): ByteArray {
        val out = ByteArrayOutputStream()

        fun writeAscii(s: String) = out.write(s.toByteArray(Charsets.US_ASCII))
        fun writeU16(v: Int) {
            out.write((v ushr 8) and 0xFF)
            out.write(v and 0xFF)
        }

        fun writeU32(v: Int) {
            out.write((v ushr 24) and 0xFF)
            out.write((v ushr 16) and 0xFF)
            out.write((v ushr 8) and 0xFF)
            out.write(v and 0xFF)
        }

        fun writeVlq(buf: ByteArrayOutputStream, value: Int) {
            var v = value
            val bytes = ArrayList<Int>()
            bytes.add(v and 0x7F)
            v = v ushr 7
            while (v > 0) {
                bytes.add((v and 0x7F) or 0x80)
                v = v ushr 7
            }
            for (i in bytes.lastIndex downTo 0) buf.write(bytes[i])
        }

        // MThd: format 1, 2 tracks, 480 PPQ
        writeAscii("MThd")
        writeU32(6)
        writeU16(1)
        writeU16(2)
        writeU16(480)

        // Track 1: Tempo 120 BPM (500,000 us) + Channel 10 drum beat
        val t1 = ByteArrayOutputStream()
        t1.write(byteArrayOf(0x00, 0xFF.toByte(), 0x51, 0x03, 0x07, 0xA1.toByte(), 0x20))
        // Drum note on Ch10 (status 0x99)
        t1.write(byteArrayOf(0x00, 0x99.toByte(), 36, 100))
        writeVlq(t1, 240)
        t1.write(byteArrayOf(0x89.toByte(), 36, 0))
        t1.write(byteArrayOf(0x00, 0xFF.toByte(), 0x2F, 0x00))
        writeAscii("MTrk")
        writeU32(t1.size())
        out.write(t1.toByteArray())

        // Track 2: Lead melody on Ch1 ("Lead Flute", program 73 Flute, notes C4 D4 E4 G4 with running status)
        val t2 = ByteArrayOutputStream()
        val nameBytes = "Lead Flute".toByteArray(Charsets.UTF_8)
        t2.write(byteArrayOf(0x00, 0xFF.toByte(), 0x03, nameBytes.size.toByte()))
        t2.write(nameBytes)
        t2.write(byteArrayOf(0x00, 0xC0.toByte(), 73))
        val melody = listOf(60, 62, 64, 67)
        for ((idx, note) in melody.withIndex()) {
            writeVlq(t2, 0)
            if (idx == 0) t2.write(0x90) // 后续复用 running status 测试
            t2.write(note)
            t2.write(100)
            writeVlq(t2, 480)
            t2.write(note)
            t2.write(0) // Note-On velocity 0 = Note-Off
        }
        t2.write(byteArrayOf(0x00, 0xFF.toByte(), 0x2F, 0x00))
        writeAscii("MTrk")
        writeU32(t2.size())
        out.write(t2.toByteArray())

        return out.toByteArray()
    }
}
