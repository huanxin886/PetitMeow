package com.aliothmoon.maafw.maa

import com.aliothmoon.maafw.BuildConfig
import com.sun.jna.Memory
import com.sun.jna.NativeLibrary
import com.sun.jna.Pointer

/**
 * 构建期推理后端运行时配置（对应 MaaFwApp #84）。
 *
 * - 默认构建（`BuildConfig.MAFW_INFERENCE_BACKEND == "onnx"`）：严守 Android ORT CPU EP 默认策略，
 *   不改写 MaaResource 执行后端，也绝不启用 XNNPACK 作为默认后端；
 * - 可选 NCNN 构建（`inference: ncnn`）：在首次 `MaaResourcePostBundle` 之前显式切换到 NCNN + CPU，
 *   并钉住 libomp 根线程避免 Tasker 重建时静态 libomp 退出引发 abort。
 */
internal object MaaResourceInferenceConfig {

    const val BACKEND_ONNX = "onnx"
    const val BACKEND_NCNN = "ncnn"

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
     * libncnn.so 静态链了 libomp，最后一个用过它的线程（旧 Tasker 的）退出时会关掉整个运行时，
     * 再初始化就断言 abort；让长寿命 worker 占住一个 OpenMP 根线程即可规避。
     */
    fun pinOpenMpRuntimeIfNcnn(
        backend: String = BuildConfig.MAFW_INFERENCE_BACKEND,
        onWarn: (String) -> Unit = {},
    ) {
        if (backend != BACKEND_NCNN) return
        runCatching {
            NativeLibrary.getInstance("ncnn").getFunction("omp_get_max_threads").invokeInt(emptyArray())
        }.onFailure { onWarn("failed to pin the OpenMP runtime: $it") }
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
