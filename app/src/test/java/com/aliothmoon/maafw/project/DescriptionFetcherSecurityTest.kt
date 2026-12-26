package com.aliothmoon.maafw.project

import com.aliothmoon.maafw.project.DescriptionFetcher.Companion.isNonPublicAddress
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.ResponseBody
import okhttp3.ResponseBody.Companion.toResponseBody
import okio.BufferedSource
import okio.buffer
import okio.source
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.InputStream
import java.net.Inet6Address
import java.net.InetAddress

/**
 * 回归验证 KT-08：
 * 1. `DescriptionFetcher` 响应正文强制 256 KiB 有界流式读取（含 chunked 未知长度流提前中止，防 OOM）；
 * 2. `InetAddress.isNonPublicAddress()` 拦截 RFC 4193 IPv6 ULA (`fc00::/7`)、文档段 (`2001:db8::/32`)、
 *    NAT64 (`64:ff9b::/96` / `64:ff9b:1::/48`) 及保留 IPv4 段 (`0.0.0.0/8`, `198.18.0.0/15`, `>=240`)。
 */
class DescriptionFetcherSecurityTest {

    @Test
    fun `readBoundedUtf8Body accepts exact limit and aborts oversized known-length and chunked streams`() {
        val max = DescriptionFetcher.MAX_BODY_BYTES
        assertEquals(256 * 1024, max)

        // 1. 恰好等于 256 KiB 时正常解码返回
        val exactText = "a".repeat(max)
        val exactBody = exactText.toResponseBody("text/markdown; charset=utf-8".toMediaType())
        assertEquals(exactText, DescriptionFetcher.readBoundedUtf8Body(exactBody, max))

        // 2. Content-Length 明确超限时立刻返回 null
        val oversizedKnown = "b".repeat(max + 1).toResponseBody("text/plain".toMediaType())
        assertNull(DescriptionFetcher.readBoundedUtf8Body(oversizedKnown, max))

        // 3. Content-Length = -1（chunked 流）超限时必须尽早中止，绝不读完 10 MiB 流导致 OOM
        val totalStreamBytes = 10 * 1024 * 1024
        var bytesDelivered = 0
        val infiniteLikeStream = object : InputStream() {
            override fun read(): Int {
                if (bytesDelivered >= totalStreamBytes) return -1
                bytesDelivered++
                return 'x'.code
            }

            override fun read(b: ByteArray, off: Int, len: Int): Int {
                val remaining = totalStreamBytes - bytesDelivered
                if (remaining <= 0) return -1
                val toRead = minOf(len, remaining)
                b.fill('x'.code.toByte(), off, off + toRead)
                bytesDelivered += toRead
                return toRead
            }
        }
        val chunkedBody = object : ResponseBody() {
            override fun contentType() = "text/plain; charset=utf-8".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = infiniteLikeStream.source().buffer()
        }
        assertNull(DescriptionFetcher.readBoundedUtf8Body(chunkedBody, max))
        assertTrue(
            "Chunked read must abort near 256 KiB cap (delivered=$bytesDelivered)",
            bytesDelivered <= max + 32 * 1024,
        )
    }

    @Test
    fun `isNonPublicAddress blocks IPv6 ULA documentation NAT64 and IPv4 reserved ranges while allowing public IPs`() {
        // IPv6 ULA (fc00::/7), 文档段 (2001:db8::/32), NAT64 (64:ff9b::/96 & 64:ff9b:1::/48), loopback/link-local
        val blockedIpv6 = listOf(
            "fc00::1",
            "fd00::1",
            "fd12:3456:789a::1",
            "2001:db8::1",
            "2001:db8:abcd::42",
            "64:ff9b::127.0.0.1",
            "64:ff9b::192.168.1.1",
            "64:ff9b::1.1.1.1",
            "64:ff9b:1::10.0.0.1",
            "::1",
            "fe80::1",
            "::",
            "ff02::1",
        )
        for (addr in blockedIpv6) {
            assertTrue("Expected IPv6 $addr to be blocked", InetAddress.getByName(addr).isNonPublicAddress())
        }

        // 显式 16 字节 IPv4-mapped 私有地址（绕过 JVM 自动解包为 Inet4Address 的构造路径）
        val rawMappedLoopback = byteArrayOf(
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0xFF.toByte(), 0xFF.toByte(),
            127, 0, 0, 1,
        )
        assertTrue(
            "Raw 16-byte ::ffff:127.0.0.1 must be blocked",
            Inet6Address.getByAddress(null, rawMappedLoopback, null).isNonPublicAddress(),
        )

        // 合法公网 IPv6 放行
        val publicIpv6 = listOf(
            "2606:4700:4700::1111",
            "2001:4860:4860::8888",
            "fbff::1",
        )
        for (addr in publicIpv6) {
            assertFalse("Expected public IPv6 $addr to pass", InetAddress.getByName(addr).isNonPublicAddress())
        }

        // 非公网 / 保留 IPv4 段拦截
        val blockedIpv4 = listOf(
            "0.0.0.1",
            "10.0.0.1",
            "100.64.0.1",
            "127.0.0.1",
            "169.254.169.254",
            "172.16.0.1",
            "192.0.2.1",
            "192.168.1.1",
            "198.18.0.1",
            "198.19.255.254",
            "198.51.100.1",
            "203.0.113.1",
            "224.0.0.1",
            "240.0.0.1",
            "255.255.255.255",
        )
        for (addr in blockedIpv4) {
            assertTrue("Expected IPv4 $addr to be blocked", InetAddress.getByName(addr).isNonPublicAddress())
        }

        // 合法公网 IPv4 放行
        val publicIpv4 = listOf(
            "1.1.1.1",
            "8.8.8.8",
            "93.184.216.34",
            "198.17.0.1",
            "198.20.0.1",
        )
        for (addr in publicIpv4) {
            assertFalse("Expected public IPv4 $addr to pass", InetAddress.getByName(addr).isNonPublicAddress())
        }
    }
}
