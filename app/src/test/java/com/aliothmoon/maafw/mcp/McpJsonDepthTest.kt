package com.aliothmoon.maafw.mcp

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * `handleMcpPost` 的解析前深度闸门
 *
 * 回归 v0.3.2 的一个 Medium：2 MiB 的 `[[[[…` 会让递归下降解析栈溢出，
 * `StackOverflowError` 继承 `Error`，原来的 `catch (Exception)` 拦不住，
 * 异常穿透到线程默认处理器会把整个进程带走。
 */
class McpJsonDepthTest {

    private val limit = McpProtocolHandler.MAX_JSON_DEPTH

    @Test
    fun `nesting beyond the limit is rejected before parsing`() {
        val deep = "[".repeat(limit + 1) + "]".repeat(limit + 1)
        assertTrue(McpProtocolHandler.exceedsJsonNestingLimit(deep))
    }

    @Test
    fun `normal payloads pass`() {
        assertFalse(McpProtocolHandler.exceedsJsonNestingLimit("""{"a":{"b":[1,2,{"c":3}]}}"""))
        assertFalse(McpProtocolHandler.exceedsJsonNestingLimit("[]"))
        assertFalse(McpProtocolHandler.exceedsJsonNestingLimit(""))
    }

    @Test
    fun `brackets inside strings do not count`() {
        val payload = "{\"text\":\"" + "[".repeat(limit * 4) + "\"}"
        assertFalse(McpProtocolHandler.exceedsJsonNestingLimit(payload))
    }

    @Test
    fun `escaped quote does not end the string early`() {
        // 字符串里先来一个转义引号，后面的方括号仍应被当作字符串内容
        val payload = "{\"text\":\"a\\\"" + "[".repeat(limit * 4) + "\"}"
        assertFalse(McpProtocolHandler.exceedsJsonNestingLimit(payload))
    }
}
