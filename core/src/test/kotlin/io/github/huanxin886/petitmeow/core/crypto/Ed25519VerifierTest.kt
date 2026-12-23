package io.github.huanxin886.petitmeow.core.crypto

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.math.BigInteger
import java.security.MessageDigest
import java.util.Base64

class Ed25519VerifierTest {

    private fun hex(s: String): ByteArray {
        val clean = s.replace(" ", "").replace("\n", "")
        require(clean.length % 2 == 0)
        return ByteArray(clean.length / 2) { i ->
            clean.substring(i * 2, i * 2 + 2).toInt(16).toByte()
        }
    }

    private fun encodeLittleEndian32(v: BigInteger): ByteArray {
        val be = v.toByteArray()
        val out = ByteArray(32)
        for (i in 0 until minOf(32, be.size)) {
            out[i] = be[be.size - 1 - i]
        }
        return out
    }

    // ---- RFC 8032 Section 7.1 官方测试向量 ----

    @Test
    fun `rfc8032 test 1 empty message verifies`() {
        val pub = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        val sig = hex(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155" +
                "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
        )
        assertTrue(Ed25519Verifier.verify(pub, ByteArray(0), sig))
    }

    @Test
    fun `rfc8032 test 2 single byte message verifies`() {
        val pub = hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")
        val msg = hex("72")
        val sig = hex(
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da" +
                "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
        )
        assertTrue(Ed25519Verifier.verify(pub, msg, sig))
    }

    @Test
    fun `rfc8032 test 3 two byte message verifies`() {
        val pub = hex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025")
        val msg = hex("af82")
        val sig = hex(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac" +
                "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
        )
        assertTrue(Ed25519Verifier.verify(pub, msg, sig))
    }

    @Test
    fun `rfc8032 test sha abc and 1024 byte message verify`() {
        // RFC 8032 Section 7.1 TEST SHA(abc)
        val pubShaAbc = hex("ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf")
        val msgShaAbc = MessageDigest.getInstance("SHA-512").digest("abc".toByteArray(Charsets.UTF_8))
        val sigShaAbc = hex(
            "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589" +
                "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704",
        )
        assertTrue(Ed25519Verifier.verify(pubShaAbc, msgShaAbc, sigShaAbc))

        // 1024-byte 长消息向量（由 RFC 8032 第 4 组私钥签发）
        val pub1024 = hex("278117fc144c72340f67d0f2316e8386ceffbf2b2428c9c51fef7c597f1d426e")
        val msg1024 = ByteArray(1024) { ((it * 37 + 13) and 0xFF).toByte() }
        val sig1024 = hex(
            "a7b05a0990312e52803d80f5732459513128ccb4ac588f1af604862af9980adb" +
                "88334e85ac26a26dc2c4a6c0a6a96bdc43f3a38d71b7911769d8973a5a8a500d",
        )
        assertTrue(Ed25519Verifier.verify(pub1024, msg1024, sig1024))
    }

    // ---- 篡改、malleability 与安全边界拒绝 ----

    @Test
    fun `rejects tampered message flipped signature wrong pubkey and invalid lengths`() {
        val pub = hex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025")
        val msg = hex("af82")
        val sig = hex(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac" +
                "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
        )

        // 1) 篡改消息
        assertFalse(Ed25519Verifier.verify(pub, hex("af83"), sig))
        assertFalse(Ed25519Verifier.verify(pub, hex("af8200"), sig))

        // 2) 签名任意位翻转（覆盖 R 与 S 两段）
        for (bitIdx in listOf(0, 15, 31, 32, 48, 63)) {
            val flipped = sig.copyOf()
            flipped[bitIdx] = (flipped[bitIdx].toInt() xor 0x01).toByte()
            assertFalse("Expected rejection when signature byte $bitIdx is flipped", Ed25519Verifier.verify(pub, msg, flipped))
        }

        // 3) 错误公钥
        val wrongPub = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        assertFalse(Ed25519Verifier.verify(wrongPub, msg, sig))

        // 4) 长度非法
        assertFalse(Ed25519Verifier.verify(pub.copyOf(31), msg, sig))
        assertFalse(Ed25519Verifier.verify(pub + byteArrayOf(0), msg, sig))
        assertFalse(Ed25519Verifier.verify(pub, msg, sig.copyOf(63)))
        assertFalse(Ed25519Verifier.verify(pub, msg, sig + byteArrayOf(0)))
    }

    @Test
    fun `rejects malleable S ge L non-canonical y ge p and small-order weak public keys`() {
        val pub = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        val sig = hex(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155" +
                "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
        )

        // 1) S' = S + L (满足数学同余但 S' >= L，必须拒收防 malleability)
        val sOrigLe = sig.copyOfRange(32, 64)
        val sOrigBe = sOrigLe.reversedArray()
        val sPlusL = BigInteger(1, sOrigBe).add(Ed25519Verifier.L)
        val malleableSig = sig.copyOfRange(0, 32) + encodeLittleEndian32(sPlusL)
        assertFalse(Ed25519Verifier.verify(pub, ByteArray(0), malleableSig))

        // S == L 也必须拒收
        val sEqLSig = sig.copyOfRange(0, 32) + encodeLittleEndian32(Ed25519Verifier.L)
        assertFalse(Ed25519Verifier.verify(pub, ByteArray(0), sEqLSig))

        // 2) 非规范 y >= p（如 y = 2^255 - 19，小端表示 edffff...7f）
        val nonCanonicalY = hex("edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f")
        assertFalse(Ed25519Verifier.verify(nonCanonicalY, ByteArray(0), sig))
        val nonCanonicalRSig = nonCanonicalY + sig.copyOfRange(32, 64)
        assertFalse(Ed25519Verifier.verify(pub, ByteArray(0), nonCanonicalRSig))

        // x == 0 && signBit == 1 (y = 1, 最高位置 1) 必须拒收
        val badZeroSign = hex("0100000000000000000000000000000000000000000000000000000000000080")
        assertFalse(Ed25519Verifier.verify(badZeroSign, ByteArray(0), sig))

        // 3) 小阶/单位元弱公钥（阶 1、2、4、8 的已知低阶点）
        val smallOrderKeys = listOf(
            // 单位元 (0, 1)
            hex("0100000000000000000000000000000000000000000000000000000000000000"),
            // 阶 2 点 (0, -1)
            hex("ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"),
            // 阶 4 点
            hex("0000000000000000000000000000000000000000000000000000000000000000"),
            // 阶 8 点 (c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a)
            hex("c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a"),
        )
        // 用 R = identity, S = 0 构造对弱公钥在代数上可满足 [0]B == R + [k]A（若不验阶）的伪造签名
        val forgedWeakSig = hex("0100000000000000000000000000000000000000000000000000000000000000") + ByteArray(32)
        for (weakKey in smallOrderKeys) {
            assertFalse(
                "Expected rejection for small-order weak public key",
                Ed25519Verifier.verify(weakKey, "forged".toByteArray(), forgedWeakSig),
            )
        }
    }

    // ---- HotfixManifestSignature 解析、策略矩阵、控制字符防走私与跨语言黄金互验 ----

    @Test
    fun `parseTrustedPublicKeys supports base64 urlsafe hex rotation and ignores malformed items`() {
        val pk1Hex = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"
        val pk2Bytes = hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")
        val pk2StdB64 = Base64.getEncoder().encodeToString(pk2Bytes)
        val pk3Bytes = hex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025")
        val pk3UrlB64NoPad = Base64.getUrlEncoder().withoutPadding().encodeToString(pk3Bytes)

        val spec = " , v1:$pk1Hex ; v2 : $pk2StdB64 , v3:$pk3UrlB64NoPad, bad_no_colon, :missing_id, v4:short==, bad id:$pk1Hex "
        val parsed = HotfixManifestSignature.parseTrustedPublicKeys(spec)

        assertEquals(setOf("v1", "v2", "v3"), parsed.keys)
        assertArrayEquals(hex(pk1Hex), parsed["v1"])
        assertArrayEquals(pk2Bytes, parsed["v2"])
        assertArrayEquals(pk3Bytes, parsed["v3"])

        // 严格解析：多行合法密钥成功；混入非法项或仅分隔符必须标记 hasErrors == true
        val multiline = HotfixManifestSignature.parseTrustedPublicKeysStrict("v1:$pk1Hex\nv2:$pk2StdB64\r\nv3:$pk3UrlB64NoPad")
        assertFalse(multiline.hasErrors)
        assertEquals(setOf("v1", "v2", "v3"), multiline.keys.keys)

        val partialBad = HotfixManifestSignature.parseTrustedPublicKeysStrict("v1:$pk1Hex,v2:not_a_valid_key")
        assertTrue(partialBad.hasErrors)
        assertEquals(listOf("v2"), partialBad.invalidEntries)

        val allBad = HotfixManifestSignature.parseTrustedPublicKeysStrict("garbage_without_colon")
        assertTrue(allBad.hasErrors)
        assertTrue(allBad.keys.isEmpty())
    }

    @Test
    fun `canonical payload builders reject control characters and normalize deterministically`() {
        // 含 \n / \r / \t 控制字符一律返回 null 拒绝字段走私
        assertNull(
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = 1,
                hotfixVersion = "0.3.12\nfake",
                minAgentAbiRev = 1L,
                requiredCustomActions = emptyList(),
                requiredCustomRecognitions = emptyList(),
                files = emptyList(),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = 1,
                hotfixVersion = "0.3.12",
                minAgentAbiRev = 1L,
                requiredCustomActions = listOf("Act\tInject"),
                requiredCustomRecognitions = emptyList(),
                files = emptyList(),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildModelManifestCanonicalPayload(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = 1L,
                scope = "all\r",
                models = emptyList(),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildModelManifestCanonicalPayload(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = 1L,
                scope = "all",
                models = listOf(
                    ModelCanonicalEntry("id", "role", "fishing", "model/a.onnx\tbad", "int8", "0.3.12", 10L, "aa".repeat(32), 1L, ""),
                ),
            ),
        )

        // 输入顺序不同与 SHA 大小写不同必须生成逐字节完全一致的 canonical payload
        val p1 = HotfixManifestSignature.buildHotfixCanonicalPayload(
            schemaVersion = 1,
            hotfixVersion = "0.3.12",
            minAgentAbiRev = 2026122208L,
            requiredCustomActions = listOf("BAction", "AAction"),
            requiredCustomRecognitions = listOf("ZReco", "AReco"),
            files = listOf(
                HotfixCanonicalFileEntry("resource/b.json", 20L, "BB".repeat(32)),
                HotfixCanonicalFileEntry("interface.json", 10L, "AA".repeat(32)),
            ),
        )
        val p2 = HotfixManifestSignature.buildHotfixCanonicalPayload(
            schemaVersion = 1,
            hotfixVersion = "0.3.12",
            minAgentAbiRev = 2026122208L,
            requiredCustomActions = listOf("AAction", "BAction"),
            requiredCustomRecognitions = listOf("AReco", "ZReco"),
            files = listOf(
                HotfixCanonicalFileEntry("interface.json", 10L, "aa".repeat(32)),
                HotfixCanonicalFileEntry("resource/b.json", 20L, "bb".repeat(32)),
            ),
        )
        assertNotNull(p1)
        assertArrayEquals(p1, p2)

        // 单射性防走私：actions/recognitions 含逗号、空串、纯空白及重复 path 一律返回 null
        assertNull(
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = 1,
                hotfixVersion = "0.3.12",
                minAgentAbiRev = 1L,
                requiredCustomActions = listOf("ActA,ActB"),
                requiredCustomRecognitions = emptyList(),
                files = emptyList(),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = 1,
                hotfixVersion = "0.3.12",
                minAgentAbiRev = 1L,
                requiredCustomActions = emptyList(),
                requiredCustomRecognitions = listOf("   "),
                files = emptyList(),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildHotfixCanonicalPayload(
                schemaVersion = 1,
                hotfixVersion = "0.3.12",
                minAgentAbiRev = 1L,
                requiredCustomActions = emptyList(),
                requiredCustomRecognitions = emptyList(),
                files = listOf(
                    HotfixCanonicalFileEntry("a.json", 1L, "aa".repeat(32)),
                    HotfixCanonicalFileEntry("a.json", 2L, "bb".repeat(32)),
                ),
            ),
        )
        assertNull(
            HotfixManifestSignature.buildModelManifestCanonicalPayload(
                schemaVersion = 1,
                version = "0.3.12",
                minAgentAbiRev = 1L,
                scope = "all",
                models = listOf(
                    ModelCanonicalEntry("m1", "r1", "fishing", "model/dup.onnx", "int8", "0.3.12", 1L, "aa".repeat(32), 1L, ""),
                    ModelCanonicalEntry("m2", "r2", "fishing", "model/dup.onnx", "int8", "0.3.12", 2L, "bb".repeat(32), 1L, ""),
                ),
            ),
        )

        // Unicode 码位序排序（与 Python 3 str 一致）：U+E000 必须排在非 BMP 代理对 U+1F600（UTF-16 首码元 0xD83D）之前
        val bmpPrivateUse = "\uE000"
        val nonBmpEmoji = "\uD83D\uDE00"
        assertTrue(HotfixManifestSignature.compareByCodePoints(bmpPrivateUse, nonBmpEmoji) < 0)
        val cpPayload = HotfixManifestSignature.buildHotfixCanonicalPayload(
            schemaVersion = 1,
            hotfixVersion = "0.3.12",
            minAgentAbiRev = 1L,
            requiredCustomActions = listOf(nonBmpEmoji, bmpPrivateUse),
            requiredCustomRecognitions = emptyList(),
            files = emptyList(),
        )!!.toString(Charsets.UTF_8)
        assertTrue(cpPayload.contains("\n$bmpPrivateUse,$nonBmpEmoji\n"))
    }

    @Test
    fun `cross-language golden signatures produced by python sign_manifest verify in kotlin`() {
        val keys = HotfixManifestSignature.parseTrustedPublicKeys(
            "v1:11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo=;v2:3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
        )

        // 1) Hotfix golden payload & signature (signed by scripts/sign_manifest.py with RFC 8032 TEST 1 private key)
        val hotfixPayload = HotfixManifestSignature.buildHotfixCanonicalPayload(
            schemaVersion = 1,
            hotfixVersion = "0.3.12-beta.1",
            minAgentAbiRev = 2026122208L,
            requiredCustomActions = listOf("PetitStartGame", "PetitAutoReel"),
            requiredCustomRecognitions = listOf("PetitSafeClaimButtonReco"),
            files = listOf(
                HotfixCanonicalFileEntry("resource/pipeline/main.json", 42L, "AA".repeat(32)),
                HotfixCanonicalFileEntry("interface.json", 128L, "bb".repeat(32)),
            ),
        )
        val hotfixSigB64 = "odnWdle5wOd/vWlA3d/bSO9QspMhizwtY6o6BFujBGLx7/i5df1QbS3qVj9UXGWXseg9di81WMS4CVbnB+djBA=="
        assertEquals(
            ManifestSignatureOutcome.VERIFIED,
            HotfixManifestSignature.verifySignedPayload(
                payload = hotfixPayload,
                alg = "ed25519",
                keyId = "v1",
                signatureValue = hotfixSigB64,
                hasSignatureBlock = true,
                isLocalSource = false,
                trustedKeys = keys,
            ),
        )
        // 支持 128-hex 签名格式与本地来源有签严格验签
        val hotfixSigHex = "a1d9d67657b9c0e77fbd6940dddfdb48ef50b293218b3c2d63aa3a045ba30462f1eff8b975fd506d2dea563f545c6597b1e83d762f3558c4b80956e707e76304"
        assertEquals(
            ManifestSignatureOutcome.VERIFIED,
            HotfixManifestSignature.verifySignedPayload(
                payload = hotfixPayload,
                alg = "ED25519",
                keyId = "v1",
                signatureValue = hotfixSigHex,
                hasSignatureBlock = true,
                isLocalSource = true,
                trustedKeys = keys,
            ),
        )

        // 2) Model manifest golden payload & signature (url 字段不入签)
        val modelPayload = HotfixManifestSignature.buildModelManifestCanonicalPayload(
            schemaVersion = 1,
            version = "0.3.12",
            minAgentAbiRev = 2026122208L,
            scope = "fishing",
            models = listOf(
                ModelCanonicalEntry(
                    id = "reticle_cls_int8",
                    role = "reticle_classifier_int8",
                    group = "fishing",
                    path = "model/coastal/reticle_cls_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = 1024L,
                    sha256 = "CC".repeat(32),
                    minAgentAbiRev = 2026122208L,
                    assetName = "petitmeow-model-reticle_cls_int8-v0.3.12.onnx",
                ),
                ModelCanonicalEntry(
                    id = "coastal_seg_int8",
                    role = "coastal_pier_segmenter_int8",
                    group = "fishing",
                    path = "model/coastal/coastal_seg_int8.onnx",
                    precision = "int8",
                    version = "0.3.12",
                    size = 2048L,
                    sha256 = "dd".repeat(32),
                    minAgentAbiRev = 2026122208L,
                    assetName = "",
                ),
            ),
        )
        val modelSigB64 = "dUVsDPHVQlHb7NpaHKeThetF4nc3e9EGKVFb0k7FSxVY+6GcGO/LCu7Q4c1NWacYiJzKNF71Aa7zbzZRHZ94Bw=="
        assertEquals(
            ManifestSignatureOutcome.VERIFIED,
            HotfixManifestSignature.verifySignedPayload(
                payload = modelPayload,
                alg = "ed25519",
                keyId = "v1",
                signatureValue = modelSigB64,
                hasSignatureBlock = true,
                isLocalSource = false,
                trustedKeys = keys,
            ),
        )

        // 3) 完整策略矩阵校验
        assertEquals(
            ManifestSignatureOutcome.SKIPPED_NO_TRUSTED_KEYS,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, null, null, null, false, false, emptyMap()),
        )
        assertEquals(
            ManifestSignatureOutcome.SKIPPED_UNSIGNED_LOCAL,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, null, null, null, false, true, keys),
        )
        assertEquals(
            ManifestSignatureOutcome.REJECTED_MISSING,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, null, null, null, false, false, keys),
        )
        assertEquals(
            ManifestSignatureOutcome.REJECTED_UNSUPPORTED_ALG,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, "rsa", "v1", hotfixSigB64, true, false, keys),
        )
        assertEquals(
            ManifestSignatureOutcome.REJECTED_UNKNOWN_KEY_ID,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, "ed25519", "v99", hotfixSigB64, true, false, keys),
        )
        // keyId 命中但与实际签发密钥不匹配 -> REJECTED_INVALID
        assertEquals(
            ManifestSignatureOutcome.REJECTED_INVALID,
            HotfixManifestSignature.verifySignedPayload(hotfixPayload, "ed25519", "v2", hotfixSigB64, true, false, keys),
        )
        // 本地来源带篡改签名 -> REJECTED_INVALID（严禁静默跳过）
        assertEquals(
            ManifestSignatureOutcome.REJECTED_INVALID,
            HotfixManifestSignature.verifySignedPayload(
                payload = hotfixPayload,
                alg = "ed25519",
                keyId = "v1",
                signatureValue = modelSigB64,
                hasSignatureBlock = true,
                isLocalSource = true,
                trustedKeys = keys,
            ),
        )
        // payload == null（如控制字符走私） -> REJECTED_INVALID
        assertEquals(
            ManifestSignatureOutcome.REJECTED_INVALID,
            HotfixManifestSignature.verifySignedPayload(null, "ed25519", "v1", hotfixSigB64, true, false, keys),
        )
    }
}
