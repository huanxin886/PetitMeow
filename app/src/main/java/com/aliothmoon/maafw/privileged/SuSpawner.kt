package com.aliothmoon.maafw.privileged

import com.topjohnwu.superuser.Shell

/**
 * libsu 共享 root shell 拉起：必须后台化，前台会阻塞整个 shell
 * 代价是 launcher 退出状态不可见，只能等 binder 超时
 */
object SuSpawner : ProcessSpawner {

    /**
     * su 默认继承 App 的挂载命名空间，降权后的 shell 在部分存储栈下进不了 Android/data；
     * 进 init 的命名空间，与 Shizuku（adbd 拉起）同一环境。nsenter 不可用时照旧。
     * 云手机 su 常运行在 u:r:kernel:s0 域，SELinux 会拦截 untrusted_app -> kernel 的 binder call/transfer；
     * 启动前自动检测 id -Z 并尝试 live 放行策略或切换域，避免云手机无法连接特权服务。
     */
    override fun wrapCommand(launcherPath: String, invocation: String): String =
        wrapCommand(launcherPath, invocation, preserveRoot = false)

    override fun wrapCommand(launcherPath: String, invocation: String, preserveRoot: Boolean): String {
        val fallbackDomains = if (preserveRoot) {
            "u:r:magisk:s0 u:r:su:s0"
        } else {
            "u:r:magisk:s0 u:r:su:s0 u:r:shell:s0"
        }
        val seLinuxPrep =
            "ctx=\$(id -Z 2>/dev/null); run_prefix=''; " +
                "case \"\$ctx\" in *:kernel:*) " +
                "patched=0; " +
                "for pol in magiskpolicy supolicy; do " +
                "if command -v \$pol >/dev/null 2>&1; then " +
                "\$pol --live 'allow untrusted_app kernel binder { call transfer }' " +
                "'allow kernel untrusted_app binder { call transfer }' >/dev/null 2>&1 && patched=1; break; fi; done; " +
                "if [ \"\$patched\" = 0 ] && command -v ksud >/dev/null 2>&1; then " +
                "ksud sepolicy patch 'allow untrusted_app kernel binder { call transfer }' >/dev/null 2>&1 && " +
                "ksud sepolicy patch 'allow kernel untrusted_app binder { call transfer }' >/dev/null 2>&1 && patched=1; fi; " +
                "if [ \"\$patched\" = 0 ] && command -v runcon >/dev/null 2>&1; then " +
                "for dom in $fallbackDomains; do " +
                "if runcon \$dom true 2>/dev/null; then run_prefix=\"runcon \$dom\"; break; fi; done; fi; " +
                ";; esac; "
        return seLinuxPrep +
            "if nsenter -t 1 -m -- true 2>/dev/null; then " +
            "nsenter -t 1 -m -- \$run_prefix $invocation >/dev/null 2>&1 & " +
            "else \$run_prefix $invocation >/dev/null 2>&1 & fi"
    }

    override fun spawn(command: String): SpawnHandle? {
        val result = Shell.cmd(command).exec()
        check(result.code == 0) {
            result.err.joinToString("\n").ifBlank { "exit code=${result.code}" }
        }
        return null
    }

    override fun run(command: String): List<String> = Shell.cmd(command).exec().out
}
