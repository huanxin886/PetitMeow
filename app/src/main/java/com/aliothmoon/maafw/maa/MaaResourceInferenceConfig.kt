package com.aliothmoon.maafw.maa

import com.aliothmoon.maafw.BuildConfig
import com.sun.jna.Memory
import com.sun.jna.NativeLibrary
import com.sun.jna.Pointer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 构建期推理后端与 OpenMP 运行时配置（对应 MaaFwApp #84）。
 *
 * - 默认构建（`BuildConfig.MAFW_INFERENCE_BACKEND == "onnx"`）：严守 Android ORT CPU EP 默认策略，
 *   不改写 MaaResource 执行后端，也绝不启用 XNNPACK 作为默认后端；
 * - 可选 NCNN 构建（`inference: ncnn`）：在首次 `MaaResourcePostBundle` 之前显式切换到 NCNN + CPU；
 * - OpenMP 根线程钉住：无论编译期后端是 `onnx` 还是 `ncnn`，运行期用户均可开启 `inferenceEp=ncnn` /
 *   `mobile_exp` 动态加载 `libncnn.so`，因此进程级统一通过常驻守护线程钉住静态 `libomp`，
 *   避免短寿命 Tasker 线程退出时关闭 OpenMP 运行时并在后续 `ncnn::Net::load_model` 触发 `SIGABRT`。
 */
internal object MaaResourceInferenceConfig {

    const val BACKEND_ONNX = "onnx"
    const val BACKEND_NCNN = "ncnn"
    internal const val OPENMP_PIN_THREAD_NAME = "petit-omp-pin"

    private val openMpPinned = AtomicBoolean(false)
    private val openMpPinLock = Any()

    @Volatile
    private var openMpKeepAliveLatch: CountDownLatch? = null

    @Volatile
    private var openMpPinThread: Thread? = null

    val isNcnnBackend: Boolean
        get() = BuildConfig.MAFW_INFERENCE_BACKEND == BACKEND_NCNN

    /** 在首次 `MaaResourcePostBundle` 之前按当前构建后端配置 MaaResource；默认 onnx 下保持 ORT CPU EP */
    fun configure(
        lib: MaaFrameworkLibrary,
        res: Pointer?,
        backend: String = BuildConfig.MAFW_INFERENCE_BACKEND,
    ): Boolean = configure(backend) { key, value ->
        setResourceIntOption(lib, res, key, value)
    }

    internal fun configure(
        backend: String,
        setIntOption: (key: Int, value: Int) -> Boolean,
    ): Boolean {
        if (backend != BACKEND_NCNN) return true
        return setIntOption(MaaResOption.INFERENCE_EXECUTION_PROVIDER, MaaInferenceExecutionProvider.NCNN) &&
            setIntOption(MaaResOption.INFERENCE_DEVICE, MaaInferenceDevice.CPU)
    }

    /**
     * `libncnn.so` 静态链接了 `libomp`，最后一个调用过它的线程（如旧 Tasker 线程）退出时会关闭整个
     * OpenMP 运行时，下一次 `ncnn::Net::load_model` 将触发 `__kmp_debug_assert` -> `SIGABRT`。
     *
     * 即使编译期后端为 `onnx`，运行期也可能按用户配置加载 `libncnn.so`，因此不再按 `backend == BACKEND_NCNN`
     * 跳过钉住；改为在进程级常驻守护线程（[OPENMP_PIN_THREAD_NAME]）上幂等执行一次 `omp_get_max_threads()`，
     * 并等该调用返回后再继续，随后守护线程永久阻塞在零 CPU 占用的 latch 上防止 `libomp` 卸载。
     */
    fun pinOpenMpRuntimeIfNcnn(
        backend: String = BuildConfig.MAFW_INFERENCE_BACKEND,
        onWarn: (String) -> Unit = {},
    ) {
        pinOpenMpRuntime(
            backend = backend,
            onWarn = onWarn,
            pinAction = ::invokeNativeOpenMpPin,
        )
    }

    /** 可注入 [pinAction] 的内部实现，便于纯 JVM 单测验证守护线程、幂等与缺失库降级行为。 */
    internal fun pinOpenMpRuntime(
        backend: String = BuildConfig.MAFW_INFERENCE_BACKEND,
        onWarn: (String) -> Unit = {},
        pinAction: () -> Unit = ::invokeNativeOpenMpPin,
    ): Boolean {
        if (openMpPinned.get()) return true
        synchronized(openMpPinLock) {
            if (openMpPinned.get()) return true
            val pinCompleted = CountDownLatch(1)
            val keepAlive = CountDownLatch(1)
            var pinError: Throwable? = null
            val thread = Thread(
                {
                    val succeeded = try {
                        pinAction()
                        true
                    } catch (t: Throwable) {
                        pinError = t
                        false
                    } finally {
                        pinCompleted.countDown()
                    }
                    if (succeeded) {
                        try {
                            keepAlive.await()
                        } catch (_: InterruptedException) {
                            // 仅在进程退出或单测重置时结束守护线程
                        }
                    }
                },
                OPENMP_PIN_THREAD_NAME,
            ).apply {
                isDaemon = true
            }
            thread.start()
            try {
                pinCompleted.await()
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                keepAlive.countDown()
                return false
            }

            val err = pinError
            if (err == null) {
                openMpKeepAliveLatch = keepAlive
                openMpPinThread = thread
                openMpPinned.set(true)
                return true
            }

            if (backend == BACKEND_NCNN || !isMissingNativeLibrary(err)) {
                onWarn("failed to pin the OpenMP runtime: $err")
            }
            return false
        }
    }

    internal fun resetOpenMpPinForTest() {
        val threadToJoin: Thread?
        synchronized(openMpPinLock) {
            openMpPinned.set(false)
            openMpKeepAliveLatch?.countDown()
            openMpKeepAliveLatch = null
            threadToJoin = openMpPinThread
            openMpPinThread = null
        }
        threadToJoin?.join(1_000L)
    }

    private fun invokeNativeOpenMpPin() {
        NativeLibrary.getInstance("ncnn").getFunction("omp_get_max_threads").invokeInt(emptyArray())
    }

    private fun isMissingNativeLibrary(error: Throwable): Boolean {
        var cur: Throwable? = error
        var depth = 0
        while (cur != null && depth < 8) {
            if (cur is UnsatisfiedLinkError) return true
            cur = cur.cause
            depth++
        }
        return false
    }

    private fun setResourceIntOption(
        lib: MaaFrameworkLibrary,
        res: Pointer?,
        key: Int,
        value: Int,
    ): Boolean {
        val memory = Memory(Int.SIZE_BYTES.toLong())
        memory.setInt(0, value)
        return lib.MaaResourceSetOption(res, key, memory, Int.SIZE_BYTES.toLong()).toInt() != 0
    }
}
