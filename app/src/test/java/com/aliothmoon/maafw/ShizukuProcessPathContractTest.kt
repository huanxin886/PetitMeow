package com.aliothmoon.maafw

import com.aliothmoon.maafw.privileged.ShizukuSpawner
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Shizuku 进程路径的行为约定，防止实现回退到 bindUserService 或后台化拉起 */
class ShizukuProcessPathContractTest {

    @Test
    fun shizukuSpawnerExecsLauncherInForeground() {
        val launcher = "/data/app/x/lib/arm64/liblauncher.so"
        val invocation = "'$launcher' --token=t"
        val command = ShizukuSpawner.wrapCommand(launcher, invocation)

        assertTrue(
            "必须前台 exec，IRemoteProcess 才追踪到服务进程本身: $command",
            command.contains("exec $invocation"),
        )
        assertFalse(
            "禁止后台化：launcher 退出状态会丢，任何进程侧失败都只能等满超时: $command",
            command.trimEnd().endsWith("&"),
        )
        assertTrue(
            "stdio 必须断开，否则管道写满会卡住服务进程: $command",
            command.contains("</dev/null >/dev/null 2>&1"),
        )
        assertTrue(
            "不可执行须秒级失败而非等超时: $command",
            command.startsWith("test -x '$launcher' || exit 126;"),
        )
    }

    @Test
    fun shizukuSpawnerEntersInitMountNamespaceOnlyWhenRootWithFallback() {
        val launcher = "/data/app/x/lib/arm64/liblauncher.so"
        val invocation = "'$launcher' --token=t"
        val command = ShizukuSpawner.wrapCommand(launcher, invocation)

        assertTrue(
            "仅当 uid=0 时探测并切入 init 挂载命名空间: $command",
            command.contains("if [ \"\$(id -u)\" = 0 ] && nsenter -t 1 -m -- true 2>/dev/null; then "),
        )
        assertTrue(
            "uid=0 且 nsenter 可用时必须前台 exec nsenter 保持进程追踪语义: $command",
            command.contains("exec nsenter -t 1 -m -- $invocation </dev/null >/dev/null 2>&1; "),
        )
        assertTrue(
            "普通 uid!=0 或 nsenter 不可用时必须走原快速前台 exec 路径: $command",
            command.endsWith("else exec $invocation </dev/null >/dev/null 2>&1; fi"),
        )
    }

    @Test
    fun launcherIncludesStorageGidsAndDegradesSetgroupsSafely() {
        val source = TestSources.resolve("src/main/native/launcher.c").readText()
        assertTrue("kRequiredShellGids 须包含 1023 (media_rw)", source.contains("1023, /* media_rw"))
        assertTrue("kRequiredShellGids 须包含 1077 (external_storage)", source.contains("1077, /* external_storage"))
        assertTrue(
            "setgroups 须支持单组探测降级以兼容不支持个别 GID 的内核",
            source.contains("apply_shell_groups") && source.contains("setgroups(1, &candidate)"),
        )
    }

    @Test
    fun launcherForksWithSigtermGraceAndCrashRecovery() {
        val source = TestSources.resolve("src/main/native/launcher.c").readText()
        assertTrue(
            "launcher 必须安装 SIGTERM 处理以承受 Shizuku 信号并给子进程宽限",
            source.contains("sigaction(SIGTERM") && source.contains("kSigtermGraceSec"),
        )
        assertTrue(
            "launcher 必须 fork 子进程并在子进程退出后按恢复日志拉起一次性回收",
            source.contains("pid_t child = fork()") && source.contains("run_recovery_if_needed"),
        )
        assertTrue(
            "已是 shell 身份时须在子进程中跳过降权而非跳过 fork",
            source.contains("demote_to_shell(void)") && source.contains("getuid() == kShellUid"),
        )
    }

    @Test
    fun bindUserServiceStackIsGone() {
        val offenders = TestSources.resolveDir("src/main/java/com/aliothmoon/maafw/privileged")
            .walkTopDown()
            .filter { it.isFile && it.extension == "kt" }
            .filter { file ->
                val text = file.readText()
                text.contains("bindUserService") ||
                    text.contains("addUserService") ||
                    text.contains("ShizukuUserServiceBinder")
            }
            .map { it.name }
            .toList()
        assertTrue(
            "Shizuku manager App 不得再进入服务拉起链路: $offenders",
            offenders.isEmpty(),
        )
    }

    @Test
    fun managerTimeoutsFollowConnector() {
        val source = TestSources.resolve("src/main/java/com/aliothmoon/maafw/privileged/RemoteServiceManager.kt").readText()
        assertTrue(
            "兜底超时必须由连接器 worstCaseConnectMs 推算",
            source.contains("worstCaseConnectMs"),
        )
        assertFalse(
            "兜底超时不得再手写常量，否则连接器超时一改就失配",
            source.contains("CONNECT_TIMEOUT_MS ="),
        )
        assertFalse(
            "getInstance / useService 默认等待不得写死数字：先于连接器超时就只剩裸超时、根因被截胡",
            Regex("""timeoutMs: Long = \d""").containsMatchIn(source),
        )
    }
}
