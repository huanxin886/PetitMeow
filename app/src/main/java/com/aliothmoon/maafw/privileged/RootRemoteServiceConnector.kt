package com.aliothmoon.maafw.privileged

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.remote.RemoteServiceImpl

object RootRemoteServiceConnector : ProcessServiceConnectorBackend(SuSpawner) {

    /** 由宿主设置层注入：开启后 ROOT 后端以 `--preserve-root` 保留 uid=0 启动，兼容云手机 INJECT_EVENTS 拦截。 */
    @Volatile
    var preserveRootProvider: () -> Boolean = { false }

    override val backend = RemoteBackend.ROOT
    override val eventPrefix = "ROOT"
    override val processNameSuffix = "root_service"
    override val serviceClass: Class<*> = RemoteServiceImpl::class.java
    override val logFileName = "root_launch_debug.log"
    override val enableCrashRecovery = true

    override fun shouldPreserveRoot(): Boolean = preserveRootProvider()
}
