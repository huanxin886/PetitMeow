package com.aliothmoon.maafw.update

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.constant.MiscConstants
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.async
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import okio.Buffer
import okio.BufferedSource
import okio.Source
import okio.Timeout
import okio.buffer
import okhttp3.ResponseBody
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.IOException
import java.security.MessageDigest

@OptIn(ExperimentalCoroutinesApi::class)
class OkHttpUpdateDownloaderTest {

    @get:Rule
    val temp = TemporaryFolder()

    private val dispatcher = UnconfinedTestDispatcher()

    @Before
    fun mockDispatchers() {
        mockkObject(MaaDispatchers, AppPaths)
        every { MaaDispatchers.IO } returns dispatcher
    }

    @After
    fun unmockDispatchers() {
        unmockkObject(MaaDispatchers, AppPaths)
    }

    @Test
    fun `downloads an apk and accepts prefixed github digest`() = runTest(dispatcher) {
        val bytes = "update-apk".toByteArray()
        val requests = mutableListOf<okhttp3.Request>()
        val downloader = downloader(bytes, requests)
        val progress = mutableListOf<Pair<Long, Long>>()

        val result = downloader.download(
            update(sha256 = "sha256:" + sha256(bytes)),
            onProgress = { downloaded, total -> progress += downloaded to total },
        )

        val downloaded = result as UpdateDownloadResult.Downloaded
        assertArrayEquals(bytes, downloaded.update.file.readBytes())
        assertTrue(downloaded.update.file.name.endsWith(".apk"))
        assertEquals(sha256(bytes), downloaded.update.sha256)
        assertEquals(listOf(0L to bytes.size.toLong(), bytes.size.toLong() to bytes.size.toLong()), progress)
        assertEquals(MiscConstants.BROWSER_UA, requests.single().header("User-Agent"))
        assertEquals(1, downloaded.update.file.parentFile!!.list()!!.size)
    }

    @Test
    fun `download carries no authorization header`() = runTest(dispatcher) {
        val requests = mutableListOf<okhttp3.Request>()
        val bytes = "mirror-apk".toByteArray()
        val downloader = downloader(bytes, requests)

        val result = downloader.download(
            update = update(
                url = "https://mirror.example.com/app.apk",
                sha256 = sha256(bytes),
                source = UpdateSource.MIRRORCHYAN,
            ),
        )

        assertEquals(UpdateDownloadResult.Downloaded::class, result::class)
        assertEquals(null, requests.single().header("Authorization"))
    }

    @Test
    fun `reuses an already verified apk without another request`() = runTest(dispatcher) {
        val bytes = "cached-apk".toByteArray()
        val requests = mutableListOf<okhttp3.Request>()
        val downloader = downloader(bytes, requests)
        val first = downloader.download(update(sha256 = sha256(bytes)))

        val second = downloader.download(update(sha256 = sha256(bytes)))

        assertEquals((first as UpdateDownloadResult.Downloaded).update.file, (second as UpdateDownloadResult.Downloaded).update.file)
        assertEquals(1, requests.size)
    }

    @Test
    fun `digest mismatch removes partial and final files`() = runTest(dispatcher) {
        val bytes = "wrong-apk".toByteArray()
        val directory = temp.newFolder("updates")
        val downloader = downloader(bytes, directory = directory)

        val result = downloader.download(update(sha256 = "0".repeat(64)))

        assertEquals(UpdateDownloadFailure.DIGEST_MISMATCH, (result as UpdateDownloadResult.Failed).reason)
        assertEquals(emptyList<String>(), directory.list()!!.toList())
    }

    @Test
    fun `http failure returns error before body bytes`() = runTest(dispatcher) {
        val directory = temp.newFolder("updates")
        val downloader = downloader("error".toByteArray(), directory = directory, code = 503)

        val result = downloader.download(update(sha256 = "0".repeat(64)))

        assertEquals(UpdateDownloadFailure.HTTP, (result as UpdateDownloadResult.Failed).reason)
        // 服务器 4xx/5xx 在拿到 body 之前就被 reject,目录里没落盘任何 .part
        assertEquals(emptyList<String>(), directory.list()!!.toList())
    }

    @Test
    fun `missing digest is rejected`() = runTest(dispatcher) {
        val directory = temp.newFolder("updates")
        val requests = mutableListOf<okhttp3.Request>()
        val downloader = downloader("apk".toByteArray(), requests, directory)

        val result = downloader.download(update(sha256 = null))

        assertEquals(UpdateDownloadFailure.INVALID_DIGEST, (result as UpdateDownloadResult.Failed).reason)
        assertTrue(requests.isEmpty())
    }

    @Test
    fun `non https url is rejected`() = runTest(dispatcher) {
        val directory = temp.newFolder("updates")
        val downloader = downloader("apk".toByteArray(), directory = directory)

        val result = downloader.download(update(url = "http://example.com/app.apk", sha256 = "0".repeat(64)))

        assertEquals(UpdateDownloadFailure.INVALID_URL, (result as UpdateDownloadResult.Failed).reason)
    }

    @Test
    fun `io failure is mapped to network failure`() = runTest(dispatcher) {
        val directory = temp.newFolder("updates")
        val client = OkHttpClient.Builder()
            .addInterceptor { throw IOException("offline") }
            .build()
        stubUpdatesDir(directory)
        val downloader = OkHttpUpdateDownloader(HttpClientHelper(client))

        val result = downloader.download(update(sha256 = "0".repeat(64)))

        assertEquals(UpdateDownloadFailure.NETWORK, (result as UpdateDownloadResult.Failed).reason)
        // IOException 在还没读到 body 之前抛,目录里没 .part
        assertEquals(emptyList<String>(), directory.list()!!.toList())
    }

    @Test
    fun `sends identity accept-encoding and no range header`() = runTest(dispatcher) {
        val bytes = "fresh-apk".toByteArray()
        val requests = mutableListOf<okhttp3.Request>()
        val downloader = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    requests += chain.request()
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("OK")
                        .body(bytes.toResponseBody(APK_MEDIA_TYPE))
                        .build()
                },
            )
            .build()
            .let {
                stubUpdatesDir(temp.newFolder("updates"))
                OkHttpUpdateDownloader(HttpClientHelper(it))
            }

        downloader.download(update(sha256 = sha256(bytes)))

        assertEquals("identity", requests.single().header("Accept-Encoding"))
        assertNull(requests.single().header("Range"))
    }

    @Test
    fun `cancelling coroutine interrupts blocked body read promptly via call cancel`() = runBlocking {
        every { MaaDispatchers.IO } returns Dispatchers.IO
        val directory = temp.newFolder("updates-cancel")
        stubUpdatesDir(directory)

        val readEntered = CountDownLatch(1)
        val streamClosed = CountDownLatch(1)
        val sawCancellation = AtomicBoolean(false)

        val blockingBody = object : ResponseBody() {
            override fun contentType() = APK_MEDIA_TYPE
            override fun contentLength() = 1024L
            override fun source(): BufferedSource = object : Source {
                override fun read(sink: Buffer, byteCount: Long): Long {
                    readEntered.countDown()
                    // 阻塞等待外部取消触发 call.cancel() -> close()，模拟 60s 慢网络读流
                    streamClosed.await(10, TimeUnit.SECONDS)
                    throw IOException("cancelled socket closed")
                }

                override fun timeout(): Timeout = Timeout.NONE
                override fun close() {
                    streamClosed.countDown()
                }
            }.buffer()
        }

        val client = OkHttpClient.Builder()
            .addInterceptor { chain ->
                val call = chain.call()
                Thread {
                    while (!call.isCanceled()) {
                        Thread.sleep(10)
                    }
                    streamClosed.countDown()
                }.apply { isDaemon = true }.start()
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(blockingBody)
                    .build()
            }
            .build()

        val downloader = OkHttpUpdateDownloader(HttpClientHelper(client))
        val t0 = System.nanoTime()
        val job = launch(Dispatchers.Default) {
            try {
                downloader.download(update(sha256 = "0".repeat(64)))
            } catch (_: CancellationException) {
                sawCancellation.set(true)
            }
        }
        assertTrue("Expected download loop to enter blocking input.read", readEntered.await(3, TimeUnit.SECONDS))
        job.cancelAndJoin()
        val elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - t0)
        assertTrue("Cancellation must unblock read promptly (took ${elapsedMs}ms)", elapsedMs < 3_000L)
        assertTrue("Cancelled download must propagate CancellationException rather than NETWORK error", sawCancellation.get())
    }

    @Test
    fun `downloadToFile deletes finalized target file if cancelled after move completes`() = runTest {
        every { MaaDispatchers.IO } returns Dispatchers.IO
        val directory = temp.newFolder("hotfix-cancel-after-move")
        val bytes = "hotfix-payload-bytes".toByteArray()
        val fileName = "petit-hotfix-cancel.zip"
        val targetFile = File(directory, fileName)
        val downloader = downloader(bytes, directory = directory)

        val callerDispatcher = StandardTestDispatcher(testScheduler)
        val sawCancel = AtomicBoolean(false)
        val job = launch(callerDispatcher) {
            try {
                downloader.downloadToFile(
                    update = update(sha256 = sha256(bytes)),
                    targetDir = directory,
                    fileName = fileName,
                )
            } catch (_: CancellationException) {
                sawCancel.set(true)
            }
        }
        // 启动协程进入 Dispatchers.IO 完成 move(part, target)，但在恢复回 callerDispatcher 前取消
        testScheduler.runCurrent()
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
        while (!targetFile.isFile && System.nanoTime() < deadline) {
            Thread.sleep(5)
        }
        assertTrue("Expected move(part, target) to complete on IO thread before cancellation", targetFile.isFile)
        // 使用 cancelAndJoin 等待真实 Dispatchers.IO 完成清理并派回 callerDispatcher，避免 advanceUntilIdle 提前返回竞态
        job.cancelAndJoin()
        advanceUntilIdle()

        assertTrue("Expected CancellationException on caller", sawCancel.get())
        assertTrue("Target file must be cleaned up after post-move cancellation", !targetFile.exists())
        assertEquals(emptyList<String>(), directory.list()!!.toList())
    }

    private fun downloader(
        body: ByteArray,
        requests: MutableList<okhttp3.Request> = mutableListOf(),
        directory: File = temp.newFolder("updates"),
        code: Int = 200,
    ): OkHttpUpdateDownloader {
        val client = OkHttpClient.Builder()
            .addInterceptor(
                Interceptor { chain ->
                    requests += chain.request()
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(code)
                        .message("ok")
                        .body(body.toResponseBody(APK_MEDIA_TYPE))
                        .build()
                },
            )
            .build()
        stubUpdatesDir(directory)
        return OkHttpUpdateDownloader(HttpClientHelper(client))
    }

    // AppPaths 由 Application.onCreate 定值，JVM 单测里没有——按仓库约定 mockkObject 替换
    private fun stubUpdatesDir(directory: File) {
        every { AppPaths.UPDATES_CACHE_DIR } returns directory
    }

    private fun update(
        url: String = "https://example.com/app.apk",
        sha256: String? = sha256("update-apk".toByteArray()),
        source: UpdateSource = UpdateSource.GITHUB,
    ) = ResolvedUpdate(
        source = source,
        version = "1.2.3",
        downloadUrl = url,
        sha256 = sha256,
    )

    private fun sha256(value: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(value)
            .joinToString("") { byte -> String.format("%02x", byte) }

    private companion object {
        val APK_MEDIA_TYPE = "application/vnd.android.package-archive".toMediaType()
    }
}
