package io.github.huanxin886.petitmeow.core.crypto

import java.math.BigInteger
import java.security.MessageDigest

/**
 * 纯 Kotlin 实现的 RFC 8032 Ed25519 验签器（Verify-Only，零外部依赖，兼容 Android API 28–37）。
 *
 * 设计与安全约束：
 * 1. 仅负责验签，不包含私钥运算逻辑，无须引入 BouncyCastle/Tink/Conscrypt 等额外依赖；
 * 2. 严格拒绝 non-canonical 标量 `S >= L`（防止签名可塑性 malleability）；
 * 3. 严格拒绝 non-canonical 点编码 `y >= p` 与 `x == 0 && signBit == 1`；
 * 4. 严格拒绝单位元与 2/4/8 小阶弱公钥（`[8]A == identity` 直接判 `false`）；
 * 5. 使用扩展扭曲爱德华兹坐标 `(X, Y, Z, T) mod p` 验证严格方程 `[S]B == R + [k]A`。
 */
object Ed25519Verifier {

    const val PUBLIC_KEY_BYTES = 32
    const val SIGNATURE_BYTES = 64

    private val ZERO = BigInteger.ZERO
    private val ONE = BigInteger.ONE
    private val TWO = BigInteger.valueOf(2L)

    /** 素域模数 `p = 2^255 - 19`。 */
    private val P: BigInteger = ONE.shiftLeft(255).subtract(BigInteger.valueOf(19L))

    /** 主子群素阶 `L = 2^252 + 27742317777372353535851937790883648493`。 */
    internal val L: BigInteger = ONE.shiftLeft(252).add(
        BigInteger("27742317777372353535851937790883648493"),
    )

    /** 扭曲爱德华兹曲线参数 `d = -121665 / 121666 mod p`。 */
    private val D: BigInteger = BigInteger.valueOf(-121665L)
        .multiply(BigInteger.valueOf(121666L).modInverse(P))
        .mod(P)

    /** `2 * d mod p`，供扩展坐标完整加法公式使用。 */
    private val D2: BigInteger = D.shiftLeft(1).mod(P)

    /** `sqrt(-1) = 2^((p - 1) / 4) mod p`。 */
    private val SQRT_M1: BigInteger = TWO.modPow(P.subtract(ONE).shiftRight(2), P)

    /** `(p - 5) / 8`，供 RFC 8032 §5.1.3 平方根恢复公式使用。 */
    private val P_MINUS_5_DIV_8: BigInteger = P.subtract(BigInteger.valueOf(5L)).shiftRight(3)

    /** 扩展坐标单位元 `(0, 1, 1, 0)`。 */
    private val IDENTITY = ExtPoint(ZERO, ONE, ONE, ZERO)

    /** RFC 8032 §5.1 标准基点 `B`（`By = 4/5 mod p`，取偶根 `Bx`）。 */
    private val BASE_POINT: ExtPoint = run {
        val by = BigInteger.valueOf(4L).multiply(BigInteger.valueOf(5L).modInverse(P)).mod(P)
        val bx = recoverX(by, signBit = 0)
            ?: error("Failed to initialize Ed25519 base point")
        ExtPoint(bx, by, ONE, bx.multiply(by).mod(P))
    }

    private class ExtPoint(
        val x: BigInteger,
        val y: BigInteger,
        val z: BigInteger,
        val t: BigInteger,
    )

    /**
     * 校验 RFC 8032 Ed25519 签名。
     *
     * @param publicKey 32 字节原始公钥编码。
     * @param message 待验签消息字节数组。
     * @param signature 64 字节原始签名（`R || S`）。
     * @return 签名完全合法且满足安全边界时返回 `true`，其余一律返回 `false`。
     */
    fun verify(publicKey: ByteArray, message: ByteArray, signature: ByteArray): Boolean {
        if (publicKey.size != PUBLIC_KEY_BYTES || signature.size != SIGNATURE_BYTES) {
            return false
        }

        val aPoint = decompressPoint(publicKey) ?: return false
        // 拒绝单位元与 2/4/8 阶小阶弱公钥，避免弱密钥攻击
        if (isSmallOrderPoint(aPoint)) {
            return false
        }

        val rBytes = signature.copyOfRange(0, 32)
        val sBytes = signature.copyOfRange(32, 64)

        // RFC 8032 §5.1.7：强制 0 <= S < L，拒收 non-canonical 标量
        val s = decodeLittleEndianUnsigned(sBytes)
        if (s >= L) {
            return false
        }

        val rPoint = decompressPoint(rBytes) ?: return false

        val sha512 = MessageDigest.getInstance("SHA-512")
        sha512.update(rBytes)
        sha512.update(publicKey)
        sha512.update(message)
        val k = decodeLittleEndianUnsigned(sha512.digest()).mod(L)

        val lhs = scalarMultiply(BASE_POINT, s)
        val rhs = add(rPoint, scalarMultiply(aPoint, k))
        return pointEquals(lhs, rhs)
    }

    /** 按 RFC 8032 §5.1.3 解压 32 字节小端编码点，严格拒绝 `y >= p` 与 `x == 0 && signBit == 1`。 */
    private fun decompressPoint(encoded: ByteArray): ExtPoint? {
        if (encoded.size != PUBLIC_KEY_BYTES) return null
        val signBit = (encoded[31].toInt() ushr 7) and 1
        val yBytes = encoded.copyOf()
        yBytes[31] = (yBytes[31].toInt() and 0x7F).toByte()
        val y = decodeLittleEndianUnsigned(yBytes)
        if (y >= P) return null

        val x = recoverX(y, signBit) ?: return null
        return ExtPoint(x, y, ONE, x.multiply(y).mod(P))
    }

    /** 从仿射纵坐标 `y` 与奇偶符号位恢复横坐标 `x`；无二次剩余或编码不规范返回 `null`。 */
    private fun recoverX(y: BigInteger, signBit: Int): BigInteger? {
        val y2 = y.multiply(y).mod(P)
        val u = y2.subtract(ONE).mod(P)
        val v = D.multiply(y2).add(ONE).mod(P)
        if (v == ZERO) return null

        val v2 = v.multiply(v).mod(P)
        val v3 = v2.multiply(v).mod(P)
        val v7 = v3.multiply(v3).mod(P).multiply(v).mod(P)
        val uv7 = u.multiply(v7).mod(P)

        var x = u.multiply(v3).mod(P).multiply(uv7.modPow(P_MINUS_5_DIV_8, P)).mod(P)
        val vx2 = v.multiply(x).mod(P).multiply(x).mod(P)
        if (vx2 != u) {
            val negU = if (u == ZERO) ZERO else P.subtract(u)
            if (vx2 != negU) return null
            x = x.multiply(SQRT_M1).mod(P)
        }
        if (x == ZERO) {
            // RFC 8032 §5.1.3：x == 0 时符号位必须为 0
            return if (signBit == 1) null else ZERO
        }
        val isOdd = if (x.testBit(0)) 1 else 0
        if (isOdd != signBit) {
            x = P.subtract(x)
        }
        return x
    }

    /** 判断 `[8]P == identity`（覆盖单位元及全部 2/4/8 小阶点）。 */
    private fun isSmallOrderPoint(pt: ExtPoint): Boolean {
        val p2 = doublePoint(pt)
        val p4 = doublePoint(p2)
        val p8 = doublePoint(p4)
        return isIdentity(p8)
    }

    private fun isIdentity(pt: ExtPoint): Boolean =
        pt.x.mod(P) == ZERO && pt.y.subtract(pt.z).mod(P) == ZERO

    private fun pointEquals(p1: ExtPoint, p2: ExtPoint): Boolean {
        val eqX = p1.x.multiply(p2.z).subtract(p2.x.multiply(p1.z)).mod(P) == ZERO
        if (!eqX) return false
        return p1.y.multiply(p2.z).subtract(p2.y.multiply(p1.z)).mod(P) == ZERO
    }

    /** RFC 8032 §5.1.4 扩展扭曲爱德华兹坐标完整点加公式（对单位元、相同点、互逆点均完备）。 */
    private fun add(p1: ExtPoint, p2: ExtPoint): ExtPoint {
        val a = p1.y.subtract(p1.x).multiply(p2.y.subtract(p2.x)).mod(P)
        val b = p1.y.add(p1.x).multiply(p2.y.add(p2.x)).mod(P)
        val c = p1.t.multiply(D2).mod(P).multiply(p2.t).mod(P)
        val d = p1.z.multiply(p2.z).shiftLeft(1).mod(P)
        val e = b.subtract(a).mod(P)
        val f = d.subtract(c).mod(P)
        val g = d.add(c).mod(P)
        val h = b.add(a).mod(P)
        return ExtPoint(
            x = e.multiply(f).mod(P),
            y = g.multiply(h).mod(P),
            z = f.multiply(g).mod(P),
            t = e.multiply(h).mod(P),
        )
    }

    /** RFC 8032 §5.1.4 扩展扭曲爱德华兹坐标倍点公式。 */
    private fun doublePoint(p1: ExtPoint): ExtPoint {
        val a = p1.x.multiply(p1.x).mod(P)
        val b = p1.y.multiply(p1.y).mod(P)
        val c = p1.z.multiply(p1.z).shiftLeft(1).mod(P)
        val h = a.add(b).mod(P)
        val xy = p1.x.add(p1.y).mod(P)
        val e = h.subtract(xy.multiply(xy)).mod(P)
        val g = a.subtract(b).mod(P)
        val f = c.add(g).mod(P)
        return ExtPoint(
            x = e.multiply(f).mod(P),
            y = g.multiply(h).mod(P),
            z = f.multiply(g).mod(P),
            t = e.multiply(h).mod(P),
        )
    }

    /** 验签标量乘（所有输入均为公开参数，使用二进制展开即可）。 */
    private fun scalarMultiply(point: ExtPoint, scalar: BigInteger): ExtPoint {
        var acc = IDENTITY
        var addend = point
        var k = scalar
        while (k.signum() > 0) {
            if (k.testBit(0)) {
                acc = add(acc, addend)
            }
            addend = doublePoint(addend)
            k = k.shiftRight(1)
        }
        return acc
    }

    /** 将小端无符号字节序列解析为非负 [BigInteger]。 */
    private fun decodeLittleEndianUnsigned(leBytes: ByteArray): BigInteger {
        val be = ByteArray(leBytes.size)
        for (i in leBytes.indices) {
            be[leBytes.size - 1 - i] = leBytes[i]
        }
        return BigInteger(1, be)
    }
}
