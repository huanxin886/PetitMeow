package com.aliothmoon.maafw.log

import com.aliothmoon.maafw.domain.SECRET_MASK
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor

/**
 * 日志离开设备前把 PI password 明文换成掩码（底层统一委托 [UnifiedRedactor]）。
 *
 * MaaFramework 的 `MaaTaskerPostTask` 会把替换后的整份 pipeline_override 写进框架日志 `log/maafw.log`，
 * 外壳拦不住，只能在往外交的那一步补：导出打包、遥测上传都走这里。
 */
internal object SecretRedaction {

    /** 长的先换：一个密码是另一个的子串时，先换短的会留下长的那截尾巴 */
    fun redactable(secrets: Collection<String>): List<String> =
        UnifiedRedactor.filterRedactableSecrets(secrets)

    /** [secrets] 须先过 [redactable] */
    fun redact(text: String, secrets: List<String>): String =
        UnifiedRedactor.redactDynamicSecrets(text, secrets, mask = SECRET_MASK)
}
