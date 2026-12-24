package com.aliothmoon.maafw.remote.internal

import android.os.Looper
import android.os.Process
import com.aliothmoon.maafw.third.Ln
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineExceptionHandler
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import java.io.File
import java.io.PrintWriter
import java.io.StringWriter
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * 特权进程协程与后台工作线程防崩防波堤：
 * - 为 [AppWatchdog] / [DisplayPinEnforcer] / [StaleFrameGuard] 等特权常驻协程提供带
 *   [CoroutineExceptionHandler] 的隔离作用域，阻止未捕获非致命异常落到默认处理器拖垮特权进程；
 * - 为轮询循环单拍提供 [runGuardedStep] / [runGuardedSuspendStep]，严格透传 [CancellationException]
 *   与 JVM 致命错误，吞并并脱敏取证其余偶发异常以维持看门狗存活；
 * - 通过 [installProcessUncaughtExceptionHandler] 在 Shizuku / Root 入口兜底进程级未捕获异常：
 *   非主 Looper 后台工作线程的非致命异常就地隔离保活，主 Looper 线程或致命错误先同步落盘取证再委托原处理器退出。
 */
object PrivilegedCoroutineGuard {

    const val PREFIX_COROUTINE = "death_coroutine"
    const val PREFIX_THREAD = "death_thread"
    const val PREFIX_FATAL = "death_fatal"

    private const val MAX_FORENSICS_BYTES = 32 * 1024
    private const val MAX_FORENSICS_FILES = 20
    private const val SAME_KEY_MIN_INTERVAL_MS = 5_000L
    private const val GLOBAL_WINDOW_MS = 60_000L
    private const val GLOBAL_MAX_NON_FATAL_WRITES = 10
    private const val TRUNCATION_MARKER = "\n... [truncated]\n"

    private val installLock = Any()
    private val rateLimitLock = Any()
    private val fileSeq = AtomicInteger(0)
    private val delegatingInThread = ThreadLocal<Boolean>()
    private val lastWriteByKeyMs = HashMap<String, Long>()
    private val recentGlobalWritesMs = ArrayDeque<Long>()

    private val logDirProviderRef = AtomicReference<(() -> String?)>({ null })
    private val isMainThreadRef = AtomicReference<((Thread) -> Boolean)>(::isAndroidMainLooperThread)

    @Volatile
    private var installedHandler: Thread.UncaughtExceptionHandler? = null

    @Volatile
    private var previousDefaultHandler: Thread.UncaughtExceptionHandler? = null

    /** 允许单测注入可控时钟，生产环境固定走系统墙钟。 */
    @Volatile
    internal var clockMs: () -> Long = System::currentTimeMillis

    /**
     * 仅将不可恢复的 JVM/类加载级错误判为致命；[CancellationException] 绝不视为致命错误。
     */
    @JvmStatic
    fun isFatalError(t: Throwable): Boolean =
        t is VirtualMachineError || t is ThreadDeath || t is LinkageError

    /** 注入或刷新特权进程当前有效的 `logDir` 提供者；未设置时写盘静默跳过绝不抛错。 */
    @JvmStatic
    fun setLogDirProvider(provider: () -> String?) {
        logDirProviderRef.set(provider)
    }

    /** 判定目标线程是否为 Android 主 Looper 线程（纯 JVM 单测环境下安全降级返回 false）。 */
    @JvmStatic
    fun isAndroidMainLooperThread(thread: Thread): Boolean =
        runCatching { Looper.getMainLooper()?.thread === thread }.getOrDefault(false)

    /**
     * 创建受保护的特权协程作用域（`SupervisorJob + dispatcher + CoroutineExceptionHandler`）：
     * - [CancellationException] 正常透传，不落盘也不回调 [onFailure]；
     * - 非致命异常：记录日志、脱敏落盘 `death_coroutine_<stamp>_<pid>.txt` 并回调 [onFailure]，
     *   绝不向上逃逸触发进程崩溃；
     * - [isFatalError]：先尽力落盘 `death_fatal_<stamp>_<pid>.txt`，再委托原默认处理器退出。
     */
    fun createGuardedScope(
        tag: String,
        dispatcher: CoroutineDispatcher,
        onFailure: ((Throwable) -> Unit)? = null,
    ): CoroutineScope {
        val handler = CoroutineExceptionHandler { _, throwable ->
            if (throwable is CancellationException) return@CoroutineExceptionHandler
            val thread = Thread.currentThread()
            if (isFatalError(throwable)) {
                safeLogError("PrivilegedCoroutineGuard[$tag]: fatal coroutine error", throwable)
                writeForensicsInternal(
                    prefix = PREFIX_FATAL,
                    tag = tag,
                    threadName = thread.name,
                    throwable = throwable,
                    bypassRateLimit = true,
                )
                delegateToPreviousDefaultHandler(thread, throwable)
                return@CoroutineExceptionHandler
            }
            safeLogError("PrivilegedCoroutineGuard[$tag]: uncaught coroutine failure", throwable)
            writeNonFatalCrashForensics(
                tag = tag,
                threadName = thread.name,
                throwable = throwable,
                prefix = PREFIX_COROUTINE,
            )
            runCatching { onFailure?.invoke(throwable) }
                .onFailure { cbErr ->
                    safeLogError("PrivilegedCoroutineGuard[$tag]: onFailure callback threw", cbErr)
                }
        }
        return CoroutineScope(SupervisorJob() + dispatcher + handler)
    }

    /**
     * 保护轮询或后台工作单拍：
     * - [CancellationException] 原样抛出，不吞取消语义；
     * - [isFatalError] 同步落盘 `death_fatal_*` 后原样抛出；
     * - 其余异常记录脱敏取证并返回 `false`，让调用方循环继续健康运行。
     */
    fun runGuardedStep(tag: String, block: () -> Unit): Boolean = try {
        block()
        true
    } catch (e: CancellationException) {
        throw e
    } catch (t: Throwable) {
        handleStepFailure(tag, t)
    }

    /** [runGuardedStep] 的挂起版本，适用于挂起轮询单拍。 */
    suspend fun runGuardedSuspendStep(tag: String, block: suspend () -> Unit): Boolean = try {
        block()
        true
    } catch (e: CancellationException) {
        throw e
    } catch (t: Throwable) {
        handleStepFailure(tag, t)
    }

    /**
     * 为独立后台守护线程提供专属 [Thread.UncaughtExceptionHandler]，
     * 即便在全局处理器安装前启动也能按同样规则隔离非致命异常并取证落盘。
     */
    @JvmStatic
    fun workerThreadExceptionHandler(tag: String): Thread.UncaughtExceptionHandler =
        Thread.UncaughtExceptionHandler { thread, throwable ->
            handleUncaughtException(thread = thread, throwable = throwable, explicitTag = tag)
        }

    /**
     * 幂等安装特权进程级 [Thread.setDefaultUncaughtExceptionHandler]：
     * - 重复安装绝不覆盖已保存的原始 [previousDefaultHandler]，防止自环递归；
     * - [logDirProvider] 非空时同步更新取证目录来源；
     * - 非主 Looper 后台工作线程抛出非致命异常时直接隔离保活并落盘 `death_thread_*.txt`；
     * - 主 Looper 线程或致命错误同步落盘 `death_fatal_*.txt` 后转发原处理器正常退出。
     */
    @JvmStatic
    @JvmOverloads
    fun installProcessUncaughtExceptionHandler(
        logDirProvider: (() -> String?)? = null,
        isMainThread: (Thread) -> Boolean = ::isAndroidMainLooperThread,
    ) {
        synchronized(installLock) {
            if (logDirProvider != null) {
                logDirProviderRef.set(logDirProvider)
            }
            isMainThreadRef.set(isMainThread)
            val existing = installedHandler
            val currentDefault = Thread.getDefaultUncaughtExceptionHandler()
            if (existing != null) {
                if (currentDefault !== existing) {
                    // 仅恢复既有守卫，严禁覆盖 previousDefaultHandler（避免第三方包装器形成 existing -> wrapper -> existing 递归环）。
                    Thread.setDefaultUncaughtExceptionHandler(existing)
                }
                return
            }
            previousDefaultHandler = currentDefault
            val handler = Thread.UncaughtExceptionHandler { thread, throwable ->
                handleUncaughtException(thread = thread, throwable = throwable, explicitTag = null)
            }
            installedHandler = handler
            Thread.setDefaultUncaughtExceptionHandler(handler)
        }
    }

    /** 供 Java 启动入口（如 `RootServiceStarter.main`）在 `Looper.prepareMainLooper()` 后无参安装。 */
    @JvmStatic
    fun installForRootStarter() {
        installProcessUncaughtExceptionHandler(
            logDirProvider = null,
            isMainThread = ::isAndroidMainLooperThread,
        )
    }

    /**
     * 脱敏落盘非致命异常取证到 `<logDir>/privileged_death/<prefix>_<stamp>_<pid>.txt`：
     * 受同键冷却与滑动窗口限流保护，限制单文件字节上限并裁剪旧文件；写盘异常全程吞并绝不二次抛错。
     */
    fun writeNonFatalCrashForensics(
        tag: String,
        threadName: String,
        throwable: Throwable,
        prefix: String = PREFIX_COROUTINE,
    ): File? = writeForensicsInternal(
        prefix = prefix,
        tag = tag,
        threadName = threadName,
        throwable = throwable,
        bypassRateLimit = false,
    )

    /** 仅限单测恢复默认未捕获处理器与清空限流状态，确保用例间零串扰。 */
    internal fun resetForTest() {
        synchronized(installLock) {
            val existing = installedHandler
            val current = Thread.getDefaultUncaughtExceptionHandler()
            if (existing != null && current === existing) {
                Thread.setDefaultUncaughtExceptionHandler(previousDefaultHandler)
            }
            installedHandler = null
            previousDefaultHandler = null
            logDirProviderRef.set { null }
            isMainThreadRef.set(::isAndroidMainLooperThread)
        }
        synchronized(rateLimitLock) {
            lastWriteByKeyMs.clear()
            recentGlobalWritesMs.clear()
        }
        fileSeq.set(0)
        delegatingInThread.remove()
        clockMs = System::currentTimeMillis
    }

    private fun handleStepFailure(tag: String, throwable: Throwable): Boolean {
        val threadName = Thread.currentThread().name
        if (isFatalError(throwable)) {
            safeLogError("PrivilegedCoroutineGuard[$tag]: fatal step error", throwable)
            writeForensicsInternal(
                prefix = PREFIX_FATAL,
                tag = tag,
                threadName = threadName,
                throwable = throwable,
                bypassRateLimit = true,
            )
            throw throwable
        }
        safeLogError("PrivilegedCoroutineGuard[$tag]: guarded step failed", throwable)
        writeNonFatalCrashForensics(
            tag = tag,
            threadName = threadName,
            throwable = throwable,
            prefix = PREFIX_COROUTINE,
        )
        return false
    }

    private fun handleUncaughtException(
        thread: Thread,
        throwable: Throwable,
        explicitTag: String?,
    ) {
        if (throwable is CancellationException) {
            safeLogWarn("PrivilegedCoroutineGuard: isolated CancellationException on thread=${thread.name}")
            return
        }
        val mainThread = runCatching { isMainThreadRef.get().invoke(thread) }.getOrDefault(false)
        val fatal = isFatalError(throwable)
        if (!mainThread && !fatal) {
            val tag = explicitTag ?: "thread:${thread.name}"
            safeLogError("PrivilegedCoroutineGuard[$tag]: isolated uncaught worker exception", throwable)
            writeNonFatalCrashForensics(
                tag = tag,
                threadName = thread.name,
                throwable = throwable,
                prefix = PREFIX_THREAD,
            )
            // 直接返回阻断向默认处理器传播，保住特权主进程与 Binder 连接存活
            return
        }
        val tag = explicitTag ?: if (mainThread) "main:${thread.name}" else "fatal:${thread.name}"
        safeLogError(
            "PrivilegedCoroutineGuard[$tag]: fatal uncaught exception (mainThread=$mainThread, fatalError=$fatal)",
            throwable,
        )
        writeForensicsInternal(
            prefix = PREFIX_FATAL,
            tag = tag,
            threadName = thread.name,
            throwable = throwable,
            bypassRateLimit = true,
        )
        delegateToPreviousDefaultHandler(thread, throwable)
    }

    private fun delegateToPreviousDefaultHandler(thread: Thread, throwable: Throwable) {
        if (delegatingInThread.get() == true) {
            return
        }
        val target = synchronized(installLock) {
            val prev = previousDefaultHandler
            val current = Thread.getDefaultUncaughtExceptionHandler()
            when {
                prev != null && prev !== installedHandler -> prev
                installedHandler == null && current != null -> current
                else -> null
            }
        }
        if (target == null) return
        delegatingInThread.set(true)
        try {
            target.uncaughtException(thread, throwable)
        } finally {
            delegatingInThread.remove()
        }
    }

    private fun writeForensicsInternal(
        prefix: String,
        tag: String,
        threadName: String,
        throwable: Throwable,
        bypassRateLimit: Boolean,
    ): File? = runCatching {
        val baseDirPath = logDirProviderRef.get().invoke()?.trim()?.takeIf(String::isNotEmpty)
            ?: return@runCatching null
        val nowMs = clockMs()
        if (!bypassRateLimit && !tryAcquireNonFatalWritePermit(prefix, tag, throwable, nowMs)) {
            return@runCatching null
        }

        val deathDir = File(baseDirPath, AppStorageRegistry.DIR_PRIVILEGED_DEATH)
        if (!deathDir.isDirectory && !deathDir.mkdirs() && !deathDir.isDirectory) {
            return@runCatching null
        }

        val pid = resolveCurrentPid()
        val stamp = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date(nowMs))
        val targetFile = allocateUniqueForensicsFile(deathDir, prefix, stamp, pid)

        val rawReport = buildForensicsReport(
            prefix = prefix,
            tag = tag,
            threadName = threadName,
            pid = pid,
            nowMs = nowMs,
            throwable = throwable,
        )
        val redacted = UnifiedRedactor.redactText(rawReport, profile = RedactionProfile.LOCAL_DIAG)
        val bounded = truncateUtf8(redacted, MAX_FORENSICS_BYTES)
        targetFile.writeText(bounded, Charsets.UTF_8)

        if (!bypassRateLimit) {
            pruneOldForensicsFiles(deathDir)
        }
        targetFile
    }.getOrNull()

    private fun tryAcquireNonFatalWritePermit(
        prefix: String,
        tag: String,
        throwable: Throwable,
        nowMs: Long,
    ): Boolean = synchronized(rateLimitLock) {
        while (recentGlobalWritesMs.isNotEmpty() && nowMs - recentGlobalWritesMs.first() > GLOBAL_WINDOW_MS) {
            recentGlobalWritesMs.removeFirst()
        }
        if (recentGlobalWritesMs.size >= GLOBAL_MAX_NON_FATAL_WRITES) {
            return false
        }
        val key = "$prefix|$tag|${throwable.javaClass.name}"
        val lastMs = lastWriteByKeyMs[key]
        if (lastMs != null && nowMs >= lastMs && nowMs - lastMs < SAME_KEY_MIN_INTERVAL_MS) {
            return false
        }
        lastWriteByKeyMs[key] = nowMs
        recentGlobalWritesMs.addLast(nowMs)
        // 控制去重表大小，防止长驻进程因动态 tag 无限增长
        if (lastWriteByKeyMs.size > 64) {
            val cutoff = nowMs - GLOBAL_WINDOW_MS
            val iter = lastWriteByKeyMs.entries.iterator()
            while (iter.hasNext()) {
                if (iter.next().value < cutoff) iter.remove()
            }
        }
        true
    }

    private fun allocateUniqueForensicsFile(
        deathDir: File,
        prefix: String,
        stamp: String,
        pid: Int,
    ): File {
        repeat(16) {
            val seq = fileSeq.incrementAndGet()
            val candidate = File(deathDir, "${prefix}_${stamp}_${pid}_${seq}.txt")
            if (runCatching { candidate.createNewFile() }.getOrDefault(false)) {
                return candidate
            }
        }
        val fallbackSeq = fileSeq.incrementAndGet()
        return File(deathDir, "${prefix}_${stamp}_${pid}_${fallbackSeq}.txt")
    }

    private fun buildForensicsReport(
        prefix: String,
        tag: String,
        threadName: String,
        pid: Int,
        nowMs: Long,
        throwable: Throwable,
    ): String {
        val readableTime = SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(Date(nowMs))
        val stack = StringWriter().also { sw ->
            PrintWriter(sw).use { pw -> throwable.printStackTrace(pw) }
        }.toString()
        return buildString(stack.length + 256) {
            append("Kind     : ").append(prefix).append('\n')
            append("Time     : ").append(readableTime).append('\n')
            append("Pid      : ").append(pid).append('\n')
            append("Tag      : ").append(tag).append('\n')
            append("Thread   : ").append(threadName).append('\n')
            append("Exception: ").append(throwable.javaClass.name).append('\n')
            append('\n')
            append(stack)
        }
    }

    private fun truncateUtf8(text: String, maxBytes: Int): String {
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.size <= maxBytes) return text
        val markerBytes = TRUNCATION_MARKER.toByteArray(Charsets.UTF_8)
        val budget = (maxBytes - markerBytes.size).coerceAtLeast(0)
        // 按 UTF-8 字节边界安全回退，避免截断多字节字符
        var end = budget
        while (end > 0 && (bytes[end].toInt() and 0xC0) == 0x80) {
            end--
        }
        return String(bytes, 0, end, Charsets.UTF_8) + TRUNCATION_MARKER
    }

    private fun pruneOldForensicsFiles(deathDir: File) {
        runCatching {
            deathDir.listFiles { f ->
                f.isFile && f.name.startsWith("death_") && f.name.endsWith(".txt", ignoreCase = true)
            }?.sortedWith(compareByDescending<File> { it.lastModified() }.thenByDescending { it.name })
                ?.drop(MAX_FORENSICS_FILES)
                ?.forEach { it.delete() }
        }
    }

    private fun resolveCurrentPid(): Int {
        val androidPid = runCatching { Process.myPid() }.getOrDefault(0)
        if (androidPid > 0) return androidPid
        // 宿主机 JVM 单测回退读取 PID；反射调用避免 Android Release R8 报 Missing class java.lang.ProcessHandle
        return runCatching {
            val handleClass = Class.forName("java.lang.ProcessHandle")
            val current = handleClass.getMethod("current").invoke(null)
            (handleClass.getMethod("pid").invoke(current) as? Number)?.toInt() ?: 0
        }.getOrDefault(0)
    }

    private fun safeLogError(message: String, throwable: Throwable) {
        runCatching { Ln.e(message, throwable) }
    }

    private fun safeLogWarn(message: String) {
        runCatching { Ln.w(message) }
    }
}
