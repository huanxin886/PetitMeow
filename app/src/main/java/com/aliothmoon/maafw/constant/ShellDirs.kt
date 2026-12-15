package com.aliothmoon.maafw.constant

import com.aliothmoon.maafw.BuildConfig
import java.io.File

/**
 * /data/local/tmp 下的固定路径
 *
 * shell 与 root 身份都属主可写可执行；外部私有目录挂 noexec、app 私有目录 shell 进不去，
 * agent 运行时与跨进程标志文件只能落这里
 */
object ShellDirs {
    private const val BASE = "/data/local/tmp"
    private const val PKG = BuildConfig.APPLICATION_ID

    /** 共享父目录，不同包名共用；修 root 遗留属主时必须连这一层一起修 */
    val AGENT_ROOT = File("$BASE/maafw-agent")

    /** agent 运行时解包根，其下按 ABI 分（maafw-agent/<applicationId>/<abi>） */
    val AGENT_DIR = File(AGENT_ROOT, PKG)

    /** PI 受控隔离镜像共享父目录；不同包名共用，修 root 遗留属主时连这一层一起修 */
    val PI_MIRROR_ROOT = File("$BASE/maafw-pi")

    /** 本包 PI 镜像工作根（maafw-pi/<applicationId>），包含活动目录 pi/ 与指纹标记 */
    val PI_MIRROR_BASE_DIR = File(PI_MIRROR_ROOT, PKG)

    /** 本包生效的 PI 镜像目录（maafw-pi/<applicationId>/pi） */
    val PI_MIRROR_DIR = File(PI_MIRROR_BASE_DIR, "pi")

    /** 特权端回退日志共享父目录；外部 logDir 不可写时落这里，避免跳过 applyGlobalOptions */
    val LOG_FALLBACK_ROOT = File("$BASE/maafw-log")

    /** 本包特权端回退日志目录（maafw-log/<applicationId>） */
    val LOG_FALLBACK_DIR = File(LOG_FALLBACK_ROOT, PKG)

    /** 强制分辨率状态标志，ScreenManager 跨进程读写 */
    val SCREEN_FLAG = File("$BASE/maa_screen_flag_$PKG")

    /** xmsf 断网归属标志，XmsfFirewall 跨进程记录本应用接管的断网规则 */
    val XMSF_FIREWALL_FLAG = File("$BASE/maa_xmsf_firewall_flag_$PKG")

    /** JNA 解压临时目录：app 私有目录 shell 身份写不进，指到 shell 可写位置 */
    const val JNA_TMPDIR = BASE
}
