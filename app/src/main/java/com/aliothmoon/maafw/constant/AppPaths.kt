package com.aliothmoon.maafw.constant

import android.content.Context
import android.os.Environment
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.File

/**
 * App 进程运行期路径单例
 *
 * [init] 在 Application.onCreate 一口气解析所有目录并定值；不保留 Context 引用
 *
 * 存储没就绪（闹钟冷启动撞上开机早期的 ENOENT / ENOTCONN）时 getExternalFilesDir 返回 null，
 * 退回它本该返回的推导路径，不崩在 onCreate——崩了闹钟链要断到下次进程启动。这期间 PI 读不到，
 * 落到 ProjectNotReady；存储就绪后同一路径照常可用
 *
 * 与 RemoteBootTrace / ServiceBootLogger 同属进程级全局，不进 Koin：路径解析早于 DI 就绪
 */
object AppPaths {
    private lateinit var initializedRoot: File
    private lateinit var initializedLogDir: File
    private lateinit var initializedFocusDir: File
    private lateinit var initializedDebugDir: File
    private lateinit var initializedUpdatesCacheDir: File

    @Volatile
    private var testRootOverride: File? = null

    @Volatile
    private var testLogDirOverride: File? = null

    @Volatile
    private var testFocusDirOverride: File? = null

    @Volatile
    private var testDebugDirOverride: File? = null

    @Volatile
    private var testUpdatesCacheDirOverride: File? = null

    @Volatile
    private var testInternalFilesDirOverride: File? = null

    @Volatile
    private var testInternalFilesDirOverridden: Boolean = false

    val ROOT: File
        get() = testRootOverride ?: initializedRoot

    val LOG_DIR: File
        get() = testLogDirOverride ?: initializedLogDir

    val FOCUS_DIR: File
        get() = testFocusDirOverride ?: initializedFocusDir

    val DEBUG_DIR: File
        get() = testDebugDirOverride ?: initializedDebugDir

    /** 更新 APK 下载缓存；挂在内部 cacheDir 下，不属于 [AppFiles] 的外部私有目录树 */
    val UPDATES_CACHE_DIR: File
        get() = testUpdatesCacheDirOverride ?: initializedUpdatesCacheDir

    private var initializedInternalFilesDir: File? = null

    /** 内部私有目录（`context.filesDir`）；未初始化（如单测未设内部目录）时为 null。 */
    val INTERNAL_FILES_DIR: File?
        get() = if (testInternalFilesDirOverridden) testInternalFilesDirOverride else initializedInternalFilesDir

    /** [ROOT] 落在推导路径上；init 早于日志树，由 Application 种好树后补记 */
    var rootFallback: Boolean = false
        private set

    fun init(context: Context) {
        val real = context.getExternalFilesDir(null)
        rootFallback = real == null
        val root = real ?: expectedExternalFilesDir(context.packageName)
        val layout = StorageLayout(externalRoot = root, internalFilesDir = context.filesDir)
        initializedRoot = layout.externalRoot
        initializedLogDir = layout.logDir
        initializedFocusDir = layout.focusDir
        initializedDebugDir = layout.debugDir
        initializedInternalFilesDir = layout.internalFilesDir
        initializedUpdatesCacheDir = File(context.cacheDir, "updates")
    }

    /** 仅单测使用：直接注入路径覆写，避免反复 `mockkObject(AppPaths)` 触发 JVMTI 类重定义。 */
    internal fun setForTest(
        root: File? = null,
        logDir: File? = null,
        focusDir: File? = null,
        debugDir: File? = null,
        updatesCacheDir: File? = null,
        internalFilesDir: File? = null,
        overrideInternalFilesDir: Boolean = false,
    ) {
        if (root != null) testRootOverride = root
        if (logDir != null) testLogDirOverride = logDir
        if (focusDir != null) testFocusDirOverride = focusDir
        if (debugDir != null) testDebugDirOverride = debugDir
        if (updatesCacheDir != null) testUpdatesCacheDirOverride = updatesCacheDir
        if (overrideInternalFilesDir) {
            testInternalFilesDirOverride = internalFilesDir
            testInternalFilesDirOverridden = true
        }
    }

    internal fun resetForTest() {
        testRootOverride = null
        testLogDirOverride = null
        testFocusDirOverride = null
        testDebugDirOverride = null
        testUpdatesCacheDirOverride = null
        testInternalFilesDirOverride = null
        testInternalFilesDirOverridden = false
    }

    /** 返回当前统一存储布局；若 [ROOT] 尚未初始化则返回 null。 */
    fun storageLayoutOrNull(): StorageLayout? =
        runCatching { StorageLayout(externalRoot = ROOT, internalFilesDir = INTERNAL_FILES_DIR) }.getOrNull()

    /** 返回当前统一存储布局（要求 [ROOT] 已初始化或被测试桩接管）。 */
    fun storageLayout(): StorageLayout =
        StorageLayout(externalRoot = ROOT, internalFilesDir = INTERNAL_FILES_DIR)

    /** 只拼路径不碰存储，与 RemoteBootTrace 同一推导 */
    @Suppress("DEPRECATION")
    private fun expectedExternalFilesDir(packageName: String) =
        File(Environment.getExternalStorageDirectory(), "Android/data/$packageName/files")
}
