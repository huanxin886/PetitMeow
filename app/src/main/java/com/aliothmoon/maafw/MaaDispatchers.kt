package com.aliothmoon.maafw

import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers

/**
 * 后台协程调度器的统一入口
 *
 * 组件内部直接引用，不为单测把 dispatcher 塞进构造参数；单测优先经 [setForTest]/[resetForTest]
 * 注入 TestDispatcher（零 JVMTI 类重定义开销），同时完全兼容既有 `mockkObject(MaaDispatchers)` 用法。
 *
 * Main 不收进来：UI/前台 scope 走 Dispatchers.Main + setMain，那是另一套可测手段
 */
object MaaDispatchers {
    @Volatile
    private var ioOverride: CoroutineDispatcher? = null

    @Volatile
    private var defaultOverride: CoroutineDispatcher? = null

    val IO: CoroutineDispatcher get() = ioOverride ?: Dispatchers.IO
    val Default: CoroutineDispatcher get() = defaultOverride ?: Dispatchers.Default

    internal fun setForTest(
        io: CoroutineDispatcher? = ioOverride,
        default: CoroutineDispatcher? = defaultOverride,
    ) {
        ioOverride = io
        defaultOverride = default
    }

    internal fun resetForTest() {
        ioOverride = null
        defaultOverride = null
    }
}
