package com.aliothmoon.maafw.util

import okhttp3.Dns
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import java.net.Inet4Address
import java.net.Inet6Address
import java.net.InetAddress
import java.net.UnknownHostException
import java.util.concurrent.Callable
import java.util.concurrent.Executors
import java.util.concurrent.Semaphore
import java.util.concurrent.ThreadFactory
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException
import java.util.concurrent.atomic.AtomicInteger

/**
 * 共享 SSRF 地址分级、URL 预检与有界并发 DNS 解析守卫（Custom Webhook 与 DescriptionFetcher 共用）。
 *
 * - 严禁绕过系统 HTTP 代理，所有 OkHttp 客户端仍继承共享实例的系统代理配置；
 * - 云元数据（`169.254.169.254`、`100.100.100.200` / `100.100.0.0/16`、`168.63.129.16`、`fd00:ec2::254`）、
 *   链路本地（`169.254.0.0/16`、`fe80::/10`）、未指定地址（`0.0.0.0/8`、`::`）及组播/保留段在任何情况下均硬拒绝；
 * - 回环、RFC1918、IPv6 ULA 与 RFC 6598 CGNAT/Tailscale（`100.64..99.*`、`100.101..127.*`）仅在用户显式授权内网时放行；
 * - 域名 DNS 解析受进程级 `Semaphore(16)` 与 5 秒超时约束，且许可在后台阻塞解析真正返回后才释放，防慢 DNS 堆积线程。
 */
object WebhookNetworkGuard {

    const val MAX_CONCURRENT_DNS_LOOKUPS: Int = 16
    const val DNS_LOOKUP_TIMEOUT_MS: Long = 5_000L

    enum class AddressClass {
        PUBLIC,
        LOCAL_ALLOWED_IF_OPT_IN,
        HARD_DENIED,
    }

    sealed interface UrlCheckResult {
        data class Allowed(val httpUrl: HttpUrl) : UrlCheckResult
        data class InvalidUrl(val reason: String) : UrlCheckResult
        data class PrivateDenied(val reason: String) : UrlCheckResult
    }

    class WebhookAddressBlockedException(
        val privateDenied: Boolean,
        message: String,
    ) : UnknownHostException(message)

    private val dnsSemaphore = Semaphore(MAX_CONCURRENT_DNS_LOOKUPS)

    private val dnsThreadSeq = AtomicInteger(0)
    private val dnsExecutor = Executors.newCachedThreadPool(
        ThreadFactory { r ->
            Thread(r, "petit-dns-${dnsThreadSeq.incrementAndGet()}").apply { isDaemon = true }
        },
    )

    private val AWS_EC2_IPV6_METADATA: ByteArray = byteArrayOf(
        0xFD.toByte(), 0x00, 0x0E, 0xC2.toByte(),
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x02, 0x54,
    )

    /** 预检 Webhook URL：仅允许无控制字符的 `http`/`https`，并对字面量 IP 与本地域名执行分级校验。 */
    fun validateWebhookUrl(rawUrl: String, allowLocalNetwork: Boolean): UrlCheckResult {
        val trimmed = rawUrl.trim()
        if (trimmed.isEmpty()) {
            return UrlCheckResult.InvalidUrl("empty_url")
        }
        if (trimmed.any { it == '\r' || it == '\n' || it == '\u0000' || it.code < 0x20 }) {
            return UrlCheckResult.InvalidUrl("control_char_in_url")
        }
        val parsed = trimmed.toHttpUrlOrNull()
            ?: return UrlCheckResult.InvalidUrl("malformed_url")
        if (parsed.scheme != "http" && parsed.scheme != "https") {
            return UrlCheckResult.InvalidUrl("unsupported_scheme")
        }
        val host = parsed.host.trim()
        if (host.isEmpty()) {
            return UrlCheckResult.InvalidUrl("empty_host")
        }
        val literal = parseIpLiteralOrNull(host)
        if (literal != null) {
            return when (classifyAddress(literal)) {
                AddressClass.PUBLIC -> UrlCheckResult.Allowed(parsed)
                AddressClass.LOCAL_ALLOWED_IF_OPT_IN ->
                    if (allowLocalNetwork) UrlCheckResult.Allowed(parsed)
                    else UrlCheckResult.PrivateDenied("private_ip_literal")
                AddressClass.HARD_DENIED -> UrlCheckResult.InvalidUrl("hard_denied_ip_literal")
            }
        }
        val lower = host.lowercase()
        val isLocalHostname = lower == "localhost" ||
            lower.endsWith(".localhost") ||
            lower.endsWith(".local") ||
            lower.endsWith(".internal")
        if (isLocalHostname && !allowLocalNetwork) {
            return UrlCheckResult.PrivateDenied("private_hostname")
        }
        return UrlCheckResult.Allowed(parsed)
    }

    /** 对任意已解析 [InetAddress] 做三态分级（兼容 4 字节 IPv4、16 字节 IPv6 与显式 `::ffff:` 映射地址）。 */
    fun classifyAddress(addr: InetAddress): AddressClass {
        val bytes = addr.address
        return when (bytes.size) {
            4 -> classifyIpv4Bytes(bytes[0], bytes[1], bytes[2], bytes[3])
            16 -> classifyIpv6Bytes(bytes)
            else -> AddressClass.HARD_DENIED
        }
    }

    /** 非公网地址统一判定（供 `DescriptionFetcher` 等严格公网场景复用）。 */
    fun isNonPublicAddress(addr: InetAddress): Boolean =
        classifyAddress(addr) != AddressClass.PUBLIC

    fun isAddressAllowed(addr: InetAddress, allowLocalNetwork: Boolean): Boolean =
        when (classifyAddress(addr)) {
            AddressClass.PUBLIC -> true
            AddressClass.LOCAL_ALLOWED_IF_OPT_IN -> allowLocalNetwork
            AddressClass.HARD_DENIED -> false
        }

    /** 构造带并发上限、超时保护与全量地址校验的 OkHttp [Dns] 实例。 */
    fun boundedDns(
        allowLocalNetwork: Boolean,
        semaphore: Semaphore = dnsSemaphore,
        timeoutMs: Long = DNS_LOOKUP_TIMEOUT_MS,
        lookup: (String) -> List<InetAddress> = { host -> Dns.SYSTEM.lookup(host) },
    ): Dns = Dns { hostname ->
        resolveBounded(
            hostname = hostname,
            allowLocalNetwork = allowLocalNetwork,
            semaphore = semaphore,
            timeoutMs = timeoutMs,
            lookup = lookup,
        )
    }

    /**
     * 有界 DNS 解析：
     * 1. 字面量 IP 直接本地解析，不占 OS DNS 线程池；
     * 2. 域名解析在 `semaphore` 许可与 `timeoutMs` 截止时间内执行，且许可由工作线程在 OS 解析真正返回后释放；
     * 3. 只要任一解析结果被硬拒绝（或未授权内网），整次解析 fail-closed 抛出 [WebhookAddressBlockedException]。
     */
    @Throws(UnknownHostException::class)
    fun resolveBounded(
        hostname: String,
        allowLocalNetwork: Boolean,
        semaphore: Semaphore = dnsSemaphore,
        timeoutMs: Long = DNS_LOOKUP_TIMEOUT_MS,
        lookup: (String) -> List<InetAddress> = { host -> Dns.SYSTEM.lookup(host) },
    ): List<InetAddress> {
        val trimmed = hostname.trim()
        if (trimmed.isEmpty()) {
            throw WebhookAddressBlockedException(privateDenied = false, message = "Empty hostname")
        }
        val literal = parseIpLiteralOrNull(trimmed)
        val resolved = if (literal != null) {
            listOf(literal)
        } else {
            resolveHostnameBounded(trimmed, semaphore, timeoutMs, lookup)
        }
        if (resolved.isEmpty()) {
            throw UnknownHostException("No addresses resolved for $trimmed")
        }
        var sawPrivateDenied = false
        for (addr in resolved) {
            when (classifyAddress(addr)) {
                AddressClass.HARD_DENIED ->
                    throw WebhookAddressBlockedException(
                        privateDenied = false,
                        message = "Blocked disallowed destination address for $trimmed",
                    )
                AddressClass.LOCAL_ALLOWED_IF_OPT_IN ->
                    if (!allowLocalNetwork) sawPrivateDenied = true
                AddressClass.PUBLIC -> Unit
            }
        }
        if (sawPrivateDenied) {
            throw WebhookAddressBlockedException(
                privateDenied = true,
                message = "Blocked private/local destination address for $trimmed",
            )
        }
        return resolved
    }

    private fun resolveHostnameBounded(
        hostname: String,
        semaphore: Semaphore,
        timeoutMs: Long,
        lookup: (String) -> List<InetAddress>,
    ): List<InetAddress> {
        val safeTimeoutMs = timeoutMs.coerceAtLeast(1L)
        val deadlineNanos = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(safeTimeoutMs)
        val acquired = try {
            semaphore.tryAcquire(safeTimeoutMs, TimeUnit.MILLISECONDS)
        } catch (ie: InterruptedException) {
            Thread.currentThread().interrupt()
            throw UnknownHostException("DNS lookup interrupted for $hostname")
        }
        if (!acquired) {
            throw UnknownHostException("DNS lookup concurrency limit reached for $hostname")
        }
        val future = try {
            dnsExecutor.submit(
                Callable {
                    try {
                        lookup(hostname)
                    } finally {
                        // 许可在阻塞 OS DNS 查询真正返回后才释放，防止超时查询无限堆积后台线程
                        semaphore.release()
                    }
                },
            )
        } catch (t: Throwable) {
            semaphore.release()
            throw UnknownHostException("Failed to schedule DNS lookup for $hostname: ${t.javaClass.simpleName}")
        }
        val remainingNanos = (deadlineNanos - System.nanoTime()).coerceAtLeast(1L)
        return try {
            future.get(remainingNanos, TimeUnit.NANOSECONDS)
        } catch (_: TimeoutException) {
            throw UnknownHostException("DNS lookup timed out for $hostname")
        } catch (ie: InterruptedException) {
            Thread.currentThread().interrupt()
            throw UnknownHostException("DNS lookup interrupted for $hostname")
        } catch (ee: java.util.concurrent.ExecutionException) {
            val cause = ee.cause
            if (cause is UnknownHostException) throw cause
            throw UnknownHostException("DNS lookup failed for $hostname: ${cause?.javaClass?.simpleName}")
        }
    }

    /** 仅解析 IPv4 / IPv6 字面量（绝不触发系统 DNS），非字面量域名返回 null。 */
    internal fun parseIpLiteralOrNull(rawHost: String): InetAddress? {
        val host = rawHost.trim().removePrefix("[").removeSuffix("]")
        if (host.isEmpty()) return null
        parseIpv4LiteralBytes(host)?.let { bytes ->
            return runCatching { Inet4Address.getByAddress(host, bytes) }.getOrNull()
        }
        if (':' in host) {
            // 仅允许合法 IPv6 字符集（十六进制、冒号与 IPv4 尾段点号），杜绝触发 DNS
            if (!host.all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' || it == ':' || it == '.' }) {
                return null
            }
            return runCatching {
                val parsed = InetAddress.getByName(host)
                if (parsed is Inet4Address || parsed is Inet6Address) parsed else null
            }.getOrNull()
        }
        return null
    }

    /**
     * 解析标准点分十进制及 POSIX `inet_aton` 十六进制/八进制/简写 IPv4 字面量（如 `0x7f000001`、`2130706433`、
     * `0177.0.0.1`、`127.1`），绝不触发系统 DNS，防止非标准数字编码绕过字面量 SSRF 预检。
     */
    private fun parseIpv4LiteralBytes(host: String): ByteArray? {
        val parts = host.split('.')
        if (parts.isEmpty() || parts.size > 4) return null
        val values = LongArray(parts.size)
        for (i in parts.indices) {
            val v = parseInetAtonPart(parts[i]) ?: return null
            values[i] = v
        }
        val combined: Long = when (values.size) {
            1 -> {
                if (values[0] > 0xFFFF_FFFFL) return null
                values[0]
            }
            2 -> {
                if (values[0] > 0xFFL || values[1] > 0xFF_FFFFL) return null
                (values[0] shl 24) or values[1]
            }
            3 -> {
                if (values[0] > 0xFFL || values[1] > 0xFFL || values[2] > 0xFFFFL) return null
                (values[0] shl 24) or (values[1] shl 16) or values[2]
            }
            4 -> {
                if (values.any { it > 0xFFL }) return null
                (values[0] shl 24) or (values[1] shl 16) or (values[2] shl 8) or values[3]
            }
            else -> return null
        }
        return byteArrayOf(
            ((combined ushr 24) and 0xFFL).toByte(),
            ((combined ushr 16) and 0xFFL).toByte(),
            ((combined ushr 8) and 0xFFL).toByte(),
            (combined and 0xFFL).toByte(),
        )
    }

    private fun parseInetAtonPart(part: String): Long? {
        if (part.isEmpty()) return null
        return when {
            part.startsWith("0x", ignoreCase = true) -> {
                val hex = part.substring(2)
                if (hex.isEmpty() || hex.length > 8 || !hex.all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }) {
                    null
                } else {
                    hex.toLongOrNull(16)
                }
            }
            part.length > 1 && part[0] == '0' -> {
                if (part.length > 12 || !part.all { it in '0'..'7' }) {
                    null
                } else {
                    part.toLongOrNull(8)
                }
            }
            else -> {
                if (part.length > 10 || !part.all(Char::isDigit)) {
                    null
                } else {
                    part.toLongOrNull(10)
                }
            }
        }?.takeIf { it in 0L..0xFFFF_FFFFL }
    }

    private fun classifyIpv4Bytes(rawB0: Byte, rawB1: Byte, rawB2: Byte, rawB3: Byte): AddressClass {
        val b0 = rawB0.toInt() and 0xFF
        val b1 = rawB1.toInt() and 0xFF
        val b2 = rawB2.toInt() and 0xFF
        val b3 = rawB3.toInt() and 0xFF

        // 硬拒绝：未指定、链路本地/云元数据、阿里云 100.100.0.0/16、Azure wireserver、文档/基准/组播/保留段
        val hardDenied = b0 == 0 ||
            (b0 == 169 && b1 == 254) ||
            (b0 == 168 && b1 == 63 && b2 == 129 && b3 == 16) ||
            (b0 == 100 && b1 == 100) ||
            (b0 == 192 && b1 == 0 && (b2 == 0 || b2 == 2)) ||
            (b0 == 198 && (b1 == 18 || b1 == 19)) ||
            (b0 == 198 && b1 == 51 && b2 == 100) ||
            (b0 == 203 && b1 == 0 && b2 == 113) ||
            b0 >= 224
        if (hardDenied) return AddressClass.HARD_DENIED

        // 内网授权放行：回环、RFC1918 私网、RFC 6598 CGNAT/Tailscale（100.64..99.* 与 100.101..127.*）
        val local = b0 == 127 ||
            b0 == 10 ||
            (b0 == 172 && b1 in 16..31) ||
            (b0 == 192 && b1 == 168) ||
            (b0 == 100 && ((b1 in 64..99) || (b1 in 101..127)))
        if (local) return AddressClass.LOCAL_ALLOWED_IF_OPT_IN

        return AddressClass.PUBLIC
    }

    private fun classifyIpv6Bytes(bytes: ByteArray): AddressClass {
        val b0 = bytes[0].toInt() and 0xFF
        val b1 = bytes[1].toInt() and 0xFF
        val b2 = bytes[2].toInt() and 0xFF
        val b3 = bytes[3].toInt() and 0xFF

        // 未指定 ::
        if (bytes.all { it == 0.toByte() }) return AddressClass.HARD_DENIED
        // 回环 ::1
        if ((0..14).all { bytes[it] == 0.toByte() } && bytes[15] == 1.toByte()) {
            return AddressClass.LOCAL_ALLOWED_IF_OPT_IN
        }
        // IPv4-mapped ::ffff:0:0/96 与已废弃 IPv4-compatible ::/96
        if ((0..9).all { bytes[it] == 0.toByte() }) {
            if (bytes[10] == 0.toByte() && bytes[11] == 0.toByte()) {
                return AddressClass.HARD_DENIED
            }
            if (bytes[10] == 0xFF.toByte() && bytes[11] == 0xFF.toByte()) {
                return classifyIpv4Bytes(bytes[12], bytes[13], bytes[14], bytes[15])
            }
        }
        // 组播 ff00::/8、链路本地 fe80::/10、废弃站本地 fec0::/10
        if (b0 == 0xFF) return AddressClass.HARD_DENIED
        if (b0 == 0xFE && (b1 and 0xC0) == 0x80) return AddressClass.HARD_DENIED
        if (b0 == 0xFE && (b1 and 0xC0) == 0xC0) return AddressClass.HARD_DENIED
        // AWS EC2 IPv6 元数据 fd00:ec2::254（属于 ULA 子集，须在 ULA 判定前硬拒绝）
        if (bytes.contentEquals(AWS_EC2_IPV6_METADATA)) return AddressClass.HARD_DENIED
        // RFC 3849 文档段 2001:db8::/32
        if (b0 == 0x20 && b1 == 0x01 && b2 == 0x0D && b3 == 0xB8) return AddressClass.HARD_DENIED
        // RFC 6052 / 8215 NAT64 64:ff9b::/96 与 64:ff9b:1::/48
        if (b0 == 0x00 && b1 == 0x64 && b2 == 0xFF && b3 == 0x9B) {
            val isWellKnownNat64 = (4..11).all { bytes[it] == 0.toByte() }
            val isLocalNat64 = bytes[4] == 0.toByte() && bytes[5] == 1.toByte()
            if (isWellKnownNat64 || isLocalNat64) return AddressClass.HARD_DENIED
        }
        // RFC 4193 ULA fc00::/7
        if ((b0 and 0xFE) == 0xFC) return AddressClass.LOCAL_ALLOWED_IF_OPT_IN

        return AddressClass.PUBLIC
    }
}
