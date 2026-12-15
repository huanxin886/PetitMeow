package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.ai.SecretCipherException
import com.aliothmoon.maafw.util.HttpClientHelper
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import okio.Buffer
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/** 纯 JVM 内存加密替身，验证明文与密文隔离且不依赖 AndroidKeyStore。 */
internal class FakeSecretCipher(
    private val failDecrypt: Boolean = false,
) : SecretCipher {
    override fun encrypt(plaintext: String): String = "enc:${plaintext.reversed()}"

    override fun decrypt(sealed: String): String {
        if (failDecrypt) throw SecretCipherException("simulated keystore failure")
        if (!sealed.startsWith("enc:")) throw SecretCipherException("invalid format")
        return sealed.removePrefix("enc:").reversed()
    }
}

/** 拦截全部 HTTP 流量在本地内存回应，保证离线测试零真实外网请求。 */
internal data class RecordedHttpCall(
    val method: String,
    val url: String,
    val authorization: String?,
    val body: String,
)

internal class OfflineHttpHarness(
    private val handler: (RecordedHttpCall) -> Pair<Int, String>,
) {
    val calls: MutableList<RecordedHttpCall> = CopyOnWriteArrayList()

    private val client: OkHttpClient = OkHttpClient.Builder()
        .addInterceptor(
            Interceptor { chain ->
                val req: Request = chain.request()
                val bodyText = req.body?.let { rb ->
                    val buf = Buffer()
                    rb.writeTo(buf)
                    buf.readUtf8()
                }.orEmpty()
                val recorded = RecordedHttpCall(
                    method = req.method,
                    url = req.url.toString(),
                    authorization = req.header("Authorization"),
                    body = bodyText,
                )
                calls += recorded
                val (statusCode, responseJson) = handler(recorded)
                Response.Builder()
                    .request(req)
                    .protocol(Protocol.HTTP_1_1)
                    .code(statusCode)
                    .message("OK")
                    .body(responseJson.toResponseBody("application/json; charset=utf-8".toMediaType()))
                    .build()
            },
        )
        .build()

    val helper: HttpClientHelper = HttpClientHelper(client)
}

/** 可控帧级 WebSocket 离线测试替身。 */
internal class FakeWebSocketSession(
    val url: String,
    val listener: QqBotWebSocketListener,
) : QqBotWebSocketSession {
    val sentFrames: MutableList<String> = CopyOnWriteArrayList()
    val closeEvents: MutableList<Pair<Int, String>> = CopyOnWriteArrayList()

    @Volatile
    var cancelled: Boolean = false

    override fun send(text: String): Boolean {
        sentFrames += text
        return true
    }

    override fun close(code: Int, reason: String): Boolean {
        closeEvents += (code to reason)
        return true
    }

    override fun cancel() {
        cancelled = true
    }

    fun emitOpen() = listener.onOpen()
    fun emitServerMessage(json: String) = listener.onMessage(json)
    fun emitServerClose(code: Int, reason: String = "") = listener.onClosed(code, reason)
    fun emitFailure(t: Throwable, httpCode: Int? = null) = listener.onFailure(t, httpCode)
}

internal class FakeWebSocketConnector(
    private val onConnected: (FakeWebSocketSession) -> Unit = {},
) : QqBotWebSocketConnector {
    val sessions: MutableList<FakeWebSocketSession> = CopyOnWriteArrayList()

    override fun connect(url: String, listener: QqBotWebSocketListener): QqBotWebSocketSession {
        val session = FakeWebSocketSession(url, listener)
        sessions += session
        onConnected(session)
        return session
    }
}

internal class FakeForegroundBridge(
    var allowStart: Boolean = true,
    var onStartCallback: (() -> Unit)? = null,
) : QqBotGatewayForegroundBridge {
    val startCount = AtomicInteger(0)
    val stopCount = AtomicInteger(0)

    override fun startForeground(): Boolean {
        startCount.incrementAndGet()
        onStartCallback?.invoke()
        return allowStart
    }

    override fun stopForeground() {
        stopCount.incrementAndGet()
    }
}
