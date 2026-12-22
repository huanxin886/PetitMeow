package com.aliothmoon.maafw.bot

import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import java.util.concurrent.TimeUnit

/** 通用 Bot WebSocket 会话薄抽象：生产封装 OkHttp [WebSocket]，纯 JVM 单测注入可控帧替身。 */
interface BotWebSocketSession {
    fun send(text: String): Boolean
    fun close(code: Int, reason: String): Boolean
    fun cancel()
}

/** 通用 Bot WebSocket 事件回调抽象。 */
interface BotWebSocketListener {
    fun onOpen()
    fun onMessage(text: String)
    fun onClosing(code: Int, reason: String)
    fun onClosed(code: Int, reason: String)
    fun onFailure(error: Throwable, httpCode: Int? = null)
}

/** 通用 Bot WebSocket 建连工厂抽象（QQ / Discord / KOOK 共享，避免反向耦合 qqbot 包）。 */
interface BotWebSocketConnector {
    fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession
}

/**
 * 生产 OkHttp WebSocket 连接器：基于进程级共享 [OkHttpClient] 通过 `newBuilder()` 派生，
 * 复用底层连接池、线程池与系统代理配置，仅将 `readTimeout` 置 0 以防止长连接在空闲期被读超时误杀。
 */
class OkHttpBotWebSocketConnector(
    baseClient: OkHttpClient,
) : BotWebSocketConnector {

    private val wsClient: OkHttpClient = baseClient.newBuilder()
        .readTimeout(0L, TimeUnit.MILLISECONDS)
        .build()

    override fun connect(url: String, listener: BotWebSocketListener): BotWebSocketSession {
        val request = Request.Builder().url(url).build()
        val socket = wsClient.newWebSocket(
            request,
            object : WebSocketListener() {
                override fun onOpen(webSocket: WebSocket, response: Response) {
                    listener.onOpen()
                }

                override fun onMessage(webSocket: WebSocket, text: String) {
                    listener.onMessage(text)
                }

                override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                    listener.onClosing(code, reason)
                    webSocket.close(code, reason)
                }

                override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                    listener.onClosed(code, reason)
                }

                override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                    listener.onFailure(t, response?.code)
                }
            },
        )
        return object : BotWebSocketSession {
            override fun send(text: String): Boolean = socket.send(text)
            override fun close(code: Int, reason: String): Boolean = socket.close(code, reason)
            override fun cancel() = socket.cancel()
        }
    }
}
