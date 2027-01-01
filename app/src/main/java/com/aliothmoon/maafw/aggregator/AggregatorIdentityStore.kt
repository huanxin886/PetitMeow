package com.aliothmoon.maafw.aggregator

import android.content.Context
import com.aliothmoon.maafw.bazaar.isValidGameUid as bazaarIsValidGameUid
import com.aliothmoon.maafw.bazaar.isValidStarCode as bazaarIsValidStarCode
import com.aliothmoon.maafw.bazaar.normalizeStarCode as bazaarNormalizeStarCode
import com.aliothmoon.maafw.security.KeystoreAesGcm
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.security.SecureRandom
import java.util.UUID
import javax.crypto.SecretKey
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 聚合站星空码与游戏 UID 校验/脱敏格式化助手（UI 与核心共享单源口径）。 */
object AggregatorFormatting {

    fun normalizeStarCode(raw: String): String = bazaarNormalizeStarCode(raw)

    fun isValidStarCode(raw: String): Boolean = bazaarIsValidStarCode(raw)

    fun isValidGameUid(raw: String): Boolean = bazaarIsValidGameUid(raw)

    /** 脱敏展示游戏 UID（仅保留首 2 位与末 2 位，其余掩码，避免在 UI 摘要或日志回显明文 9 位 UID）。 */
    fun maskUid(rawUid: String): String {
        val clean = rawUid.trim()
        if (clean.isEmpty()) return ""
        if (clean.length <= 4) return "****"
        return "${clean.take(2)}${"*".repeat(clean.length - 4)}${clean.takeLast(2)}"
    }
}

/** 聚合站发布凭据加解密抽象（生产绑定 AndroidKeyStore，宿主单测可注入内存密钥）。 */
interface AggregatorSecretCipher {
    fun seal(plaintext: String): String?
    fun open(sealed: String): String?
}

/**
 * 聚合站 Token 默认加密器：
 * - Android 运行时严格绑定 `AndroidKeyStore` AES-256-GCM（alias 固定为 `maafw.aggregator-tokens`），
 *   严禁降级为明文或软件密钥；
 * - 宿主 JVM 单元测试无 `AndroidKeyStore` 时，使用进程内临时随机 AES-256 密钥保证往返测试可靠。
 */
object DefaultAggregatorSecretCipher : AggregatorSecretCipher {
    private const val KEY_ALIAS: String = "maafw.aggregator-tokens"
    const val SEALED_PREFIX: String = "enc:v1:"

    private val jvmFallbackKey: SecretKey by lazy(LazyThreadSafetyMode.SYNCHRONIZED) {
        KeystoreAesGcm.createSoftwareKey()
    }

    override fun seal(plaintext: String): String? {
        if (plaintext.isEmpty()) return null
        return try {
            val parts = if (KeystoreAesGcm.isAndroidKeyStoreAvailable() || KeystoreAesGcm.isAndroidRuntime()) {
                KeystoreAesGcm.encryptWithKeystore(KEY_ALIAS, plaintext)
            } else {
                KeystoreAesGcm.encryptParts(plaintext, jvmFallbackKey, explicitIv = null)
            }
            SEALED_PREFIX + KeystoreAesGcm.encodeCombinedBase64(parts)
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.e(e, "AggregatorSecretCipher: failed to seal token")
            null
        }
    }

    override fun open(sealed: String): String? {
        if (!sealed.startsWith(SEALED_PREFIX)) return null
        return try {
            val parts = KeystoreAesGcm.decodeCombinedBase64(sealed.removePrefix(SEALED_PREFIX))
            if (KeystoreAesGcm.isAndroidKeyStoreAvailable() || KeystoreAesGcm.isAndroidRuntime()) {
                KeystoreAesGcm.decryptWithKeystore(KEY_ALIAS, parts)
            } else {
                KeystoreAesGcm.decryptParts(parts.iv, parts.ciphertext, jvmFallbackKey)
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "AggregatorSecretCipher: failed to open sealed token")
            null
        }
    }
}

/** 常用发布身份配置（支持多账号快捷切换）。 */
@Serializable
data class AggregatorIdentityProfile(
    val id: String,
    val label: String = "",
    val starCode: String = "",
    val authorName: String = "",
    val authorUid: String = "",
)

@Serializable
data class AggregatorIdentitiesState(
    val profiles: List<AggregatorIdentityProfile> = emptyList(),
    val defaultId: String? = null,
) {
    fun defaultIdentity(): AggregatorPublishIdentity {
        val chosen = profiles.firstOrNull { it.id == defaultId } ?: profiles.firstOrNull()
        return if (chosen != null) {
            AggregatorPublishIdentity(
                starCode = chosen.starCode,
                authorName = chosen.authorName,
                authorUid = chosen.authorUid,
            )
        } else {
            AggregatorPublishIdentity()
        }
    }
}

@Serializable
data class VegetablePriceDraftRow(
    val starCode: String = "",
    val authorName: String = "",
    val gameUid: String = "",
    val cropName: String = "",
    val price: String = "",
    val note: String = "",
)

@Serializable
data class FeaturedFlowerDraftRow(
    val flower: String = "",
    val starCode: String = "",
)

@Serializable
data class ConsignmentDraftRow(
    val itemName: String = "",
    val itemCount: String = "1",
)

/** 各频道未提交发布草稿（密封层级，持久化与扫描回填共用）。 */
@Serializable
sealed interface AggregatorPublishDraft {
    @Serializable
    @SerialName("shop")
    data class Shop(
        val names: String = "",
        val identity: AggregatorPublishIdentity? = null,
    ) : AggregatorPublishDraft

    @Serializable
    @SerialName("vegetable_price")
    data class VegetablePrice(
        val rows: List<VegetablePriceDraftRow> = emptyList(),
    ) : AggregatorPublishDraft

    @Serializable
    @SerialName("featured_flower")
    data class FeaturedFlower(
        val rows: List<FeaturedFlowerDraftRow> = emptyList(),
    ) : AggregatorPublishDraft

    @Serializable
    @SerialName("consignment")
    data class Consignment(
        val rows: List<ConsignmentDraftRow> = emptyList(),
        val identity: AggregatorPublishIdentity? = null,
    ) : AggregatorPublishDraft

    @Serializable
    @SerialName("wanted")
    data class Wanted(
        val itemName: String = "",
        val itemCount: String = "1",
        val post: String = "",
        val identity: AggregatorPublishIdentity? = null,
    ) : AggregatorPublishDraft
}

@Serializable
private data class IdentitiesFile(
    val schemaVersion: Int = 1,
    val profiles: List<AggregatorIdentityProfile> = emptyList(),
    val defaultId: String? = null,
)

@Serializable
private data class SealedOwnerTokenRecord(
    val sealedToken: String,
    val windowKey: String = "",
    val updatedAtMs: Long = 0L,
)

@Serializable
private data class SealedTokensFile(
    val schemaVersion: Int = 1,
    val sealedClientToken: String = "",
    val ownerTokensByChannel: Map<String, Map<String, SealedOwnerTokenRecord>> = emptyMap(),
)

@Serializable
private data class LikesFile(
    val schemaVersion: Int = 1,
    val keys: List<String> = emptyList(),
)

@Serializable
private data class DraftsFile(
    val schemaVersion: Int = 1,
    val draftsByChannel: Map<String, AggregatorPublishDraft> = emptyMap(),
)

/**
 * 聚合站本地身份、加密发布凭据、`MyPosts` 归属令牌、发布草稿与点赞记录存储。
 *
 * 安全红线：
 * - `clientToken` 与全部 `ownerToken` 仅以 `enc:v1:` AES-256-GCM 密文落盘，绝不明文落盘或写日志；
 * - 带刷新窗口的频道（`SHOP` / `VEGETABLE_PRICE`）的过期归属令牌会在读取时自动裁剪；
 * - 点赞集合上限 2,000 条（FIFO 裁剪），草稿与身份通过 [GuardedJsonStore] 原子写盘。
 */
class AggregatorIdentityStore(
    private val rootDir: File,
    private val secretCipher: AggregatorSecretCipher = DefaultAggregatorSecretCipher,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
) {
    constructor(
        context: Context,
        deferInitialLoad: Boolean = false,
    ) : this(
        rootDir = File((context.applicationContext ?: context).filesDir, DIR_NAME),
        deferInitialLoad = deferInitialLoad,
    )

    private val lock = Any()
    private val random = SecureRandom()

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    private val _identities = MutableStateFlow(AggregatorIdentitiesState())
    val identities: StateFlow<AggregatorIdentitiesState> = _identities.asStateFlow()

    private val _likes = MutableStateFlow<Set<String>>(emptySet())
    val likes: StateFlow<Set<String>> = _likes.asStateFlow()

    private val _drafts = MutableStateFlow<Map<AggregatorChannel, AggregatorPublishDraft>>(emptyMap())
    val drafts: StateFlow<Map<AggregatorChannel, AggregatorPublishDraft>> = _drafts.asStateFlow()

    private var cachedTokensFile: SealedTokensFile = SealedTokensFile()
    private var likesOrdered: LinkedHashSet<String> = LinkedHashSet()
    private var draftsMap: LinkedHashMap<AggregatorChannel, AggregatorPublishDraft> = LinkedHashMap()

    private val identitiesGuard = GuardedJsonStore(
        storeName = "AggregatorIdentityStore.identities",
        fileProvider = { File(rootDir, IDENTITIES_FILE) },
        decoder = { raw -> AppJson.Lenient.decodeFromString<IdentitiesFile>(raw) },
        encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    private val tokensGuard = GuardedJsonStore(
        storeName = "AggregatorIdentityStore.tokens",
        fileProvider = { File(rootDir, TOKENS_FILE) },
        decoder = { raw -> AppJson.Lenient.decodeFromString<SealedTokensFile>(raw) },
        encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    private val likesGuard = GuardedJsonStore(
        storeName = "AggregatorIdentityStore.likes",
        fileProvider = { File(rootDir, LIKES_FILE) },
        decoder = { raw -> AppJson.Lenient.decodeFromString<LikesFile>(raw) },
        encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    private val draftsGuard = GuardedJsonStore(
        storeName = "AggregatorIdentityStore.drafts",
        fileProvider = { File(rootDir, DRAFTS_FILE) },
        decoder = { raw -> AppJson.Lenient.decodeFromString<DraftsFile>(raw) },
        encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    init {
        if (!deferInitialLoad) {
            reload()
        }
    }

    /** 仅在尚未从磁盘加载过时在调用线程执行一次重载（供后台 IO 协程与首用前幂等初始化）。 */
    fun ensureLoaded() {
        if (loadedFromDisk) return
        synchronized(lock) {
            if (!loadedFromDisk) {
                reloadLocked()
            }
        }
    }

    fun reload() {
        synchronized(lock) {
            reloadLocked()
        }
    }

    private fun ensureLoadedLocked() {
        if (!loadedFromDisk) {
            reloadLocked()
        }
    }

    private fun reloadLocked() {
        val loadedIds = identitiesGuard.load(nowMs = clock())
        _identities.value = sanitizeIdentities(
            AggregatorIdentitiesState(
                profiles = loadedIds?.profiles.orEmpty(),
                defaultId = loadedIds?.defaultId,
            ),
        )
        cachedTokensFile = tokensGuard.load(nowMs = clock()) ?: SealedTokensFile()

        likesOrdered.clear()
        val loadedLikes = likesGuard.load(nowMs = clock())?.keys.orEmpty()
        for (k in loadedLikes.takeLast(MAX_LIKES)) {
            val trimmed = k.trim()
            if (trimmed.isNotEmpty()) likesOrdered.add(trimmed)
        }
        _likes.value = likesOrdered.toSet()

        draftsMap.clear()
        val loadedDrafts = draftsGuard.load(nowMs = clock())?.draftsByChannel.orEmpty()
        for ((wire, draft) in loadedDrafts) {
            val ch = AggregatorChannel.fromWireId(wire) ?: continue
            draftsMap[ch] = draft
        }
        _drafts.value = draftsMap.toMap()
        loadedFromDisk = true
    }

    /**
     * 获取或首次生成本机随机 256-bit 发布客户端令牌（仅在 Keystore 加密落盘成功后生效）。
     * 若加密或持久化失败，抛出 [IllegalStateException] 拒绝以明文回落。
     */
    fun getOrCreateClientToken(): String = synchronized(lock) {
        ensureLoadedLocked()
        val existingSealed = cachedTokensFile.sealedClientToken
        if (existingSealed.isNotBlank()) {
            secretCipher.open(existingSealed)?.takeIf(String::isNotBlank)?.let { return@synchronized it }
        }
        val bytes = ByteArray(32)
        random.nextBytes(bytes)
        val fresh = bytes.toLowerHex()
        val sealed = secretCipher.seal(fresh)
            ?: throw IllegalStateException("Failed to seal aggregator client token")
        val next = cachedTokensFile.copy(sealedClientToken = sealed)
        if (!tokensGuard.save(next, nowMs = clock())) {
            throw IllegalStateException("Failed to persist sealed aggregator client token")
        }
        cachedTokensFile = next
        fresh
    }

    fun defaultPublishIdentity(): AggregatorPublishIdentity = _identities.value.defaultIdentity()

    fun saveIdentities(state: AggregatorIdentitiesState): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val sanitized = sanitizeIdentities(state)
        val ok = identitiesGuard.save(
            IdentitiesFile(profiles = sanitized.profiles, defaultId = sanitized.defaultId),
            nowMs = clock(),
        )
        if (ok) {
            _identities.value = sanitized
        }
        ok
    }

    fun upsertIdentity(
        profile: AggregatorIdentityProfile,
        setAsDefault: Boolean = false,
    ): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val current = _identities.value
        val id = profile.id.trim().takeIf(AggregatorListingParser::isSafeResourceId)
            ?: "id-${UUID.randomUUID().toString().take(8)}"
        val normalized = sanitizeProfile(profile.copy(id = id))
        val list = current.profiles.toMutableList()
        val existingIdx = list.indexOfFirst { it.id == id }
        if (existingIdx >= 0) {
            list[existingIdx] = normalized
        } else {
            if (list.size >= MAX_IDENTITIES) return@synchronized false
            list.add(normalized)
        }
        val nextDefault = if (setAsDefault || current.defaultId == null) id else current.defaultId
        saveIdentities(AggregatorIdentitiesState(profiles = list, defaultId = nextDefault))
    }

    fun removeIdentity(profileId: String): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val current = _identities.value
        val nextProfiles = current.profiles.filterNot { it.id == profileId }
        if (nextProfiles.size == current.profiles.size) return@synchronized false
        val nextDefault = if (current.defaultId == profileId) nextProfiles.firstOrNull()?.id else current.defaultId
        saveIdentities(AggregatorIdentitiesState(profiles = nextProfiles, defaultId = nextDefault))
    }

    fun setDefaultIdentity(profileId: String?): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val current = _identities.value
        val valid = profileId?.takeIf { id -> current.profiles.any { it.id == id } }
        saveIdentities(current.copy(defaultId = valid))
    }

    fun recordOwnerToken(
        channel: AggregatorChannel,
        postId: String,
        ownerToken: String,
        nowMs: Long = clock(),
    ): Boolean = recordOwnerTokens(
        channel = channel,
        entries = listOf(OwnedPostTokenEntry(id = postId, ownerToken = ownerToken)),
        nowMs = nowMs,
    )

    /** 加密保存发布成功返回的帖子归属令牌（用于后续 `/api/my-posts` 与下架操作）。 */
    fun recordOwnerTokens(
        channel: AggregatorChannel,
        entries: List<OwnedPostTokenEntry>,
        nowMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        if (entries.isEmpty()) return@synchronized true
        val currentWindow = AggregatorClock.windowKey(channel.endpoint, nowMs, AggregatorSource.CN)
        val byChannel = cachedTokensFile.ownerTokensByChannel.mapValues { LinkedHashMap(it.value) }.toMutableMap()
        val channelMap = byChannel.getOrPut(channel.wireId) { LinkedHashMap() }
        pruneExpiredChannelTokens(channel, channelMap, currentWindow)

        var addedAny = false
        for (entry in entries) {
            val id = entry.id.trim()
            val token = entry.ownerToken.trim()
            if (!AggregatorListingParser.isSafeResourceId(id) || token.isEmpty() || token.length > AggregatorClient.MAX_TOKEN_LENGTH) {
                continue
            }
            val sealed = secretCipher.seal(token) ?: continue
            channelMap[id] = SealedOwnerTokenRecord(
                sealedToken = sealed,
                windowKey = currentWindow,
                updatedAtMs = nowMs,
            )
            addedAny = true
        }
        if (!addedAny) return@synchronized false
        while (channelMap.size > AggregatorClient.MY_POSTS_TOKENS_PER_GROUP) {
            val oldestKey = channelMap.entries.minByOrNull { it.value.updatedAtMs }?.key ?: break
            channelMap.remove(oldestKey)
        }
        val nextFile = cachedTokensFile.copy(ownerTokensByChannel = byChannel)
        val ok = tokensGuard.save(nextFile, nowMs = nowMs)
        if (ok) cachedTokensFile = nextFile
        ok
    }

    fun removeOwnerToken(channel: AggregatorChannel, postId: String): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val existingMap = cachedTokensFile.ownerTokensByChannel[channel.wireId] ?: return@synchronized true
        if (postId !in existingMap) return@synchronized true
        val byChannel = cachedTokensFile.ownerTokensByChannel.mapValues { LinkedHashMap(it.value) }.toMutableMap()
        byChannel[channel.wireId]?.remove(postId)
        val nextFile = cachedTokensFile.copy(ownerTokensByChannel = byChannel)
        val ok = tokensGuard.save(nextFile, nowMs = clock())
        if (ok) cachedTokensFile = nextFile
        ok
    }

    fun getOwnerToken(
        channel: AggregatorChannel,
        postId: String,
        nowMs: Long = clock(),
    ): String? = synchronized(lock) {
        ensureLoadedLocked()
        val record = cachedTokensFile.ownerTokensByChannel[channel.wireId]?.get(postId) ?: return@synchronized null
        val currentWindow = AggregatorClock.windowKey(channel.endpoint, nowMs, AggregatorSource.CN)
        if (currentWindow.isNotEmpty() && record.windowKey != currentWindow) return@synchronized null
        secretCipher.open(record.sealedToken)?.takeIf(String::isNotBlank)
    }

    /** 解密并返回所有当前窗口仍有效的帖子归属令牌（自动裁剪已过期窗口条目）。 */
    fun getAllOwnerTokens(nowMs: Long = clock()): Map<AggregatorChannel, Map<String, String>> = synchronized(lock) {
        ensureLoadedLocked()
        val out = LinkedHashMap<AggregatorChannel, Map<String, String>>(AggregatorChannel.entries.size)
        var prunedAny = false
        val mutableCopy = cachedTokensFile.ownerTokensByChannel.mapValues { LinkedHashMap(it.value) }.toMutableMap()

        for (channel in AggregatorChannel.entries) {
            val currentWindow = AggregatorClock.windowKey(channel.endpoint, nowMs, AggregatorSource.CN)
            val rawMap = mutableCopy[channel.wireId]
            if (rawMap == null || rawMap.isEmpty()) {
                out[channel] = emptyMap()
                continue
            }
            if (pruneExpiredChannelTokens(channel, rawMap, currentWindow)) {
                prunedAny = true
            }
            val decrypted = LinkedHashMap<String, String>(rawMap.size)
            for ((postId, rec) in rawMap) {
                val plain = secretCipher.open(rec.sealedToken)
                if (!plain.isNullOrBlank()) {
                    decrypted[postId] = plain
                }
            }
            out[channel] = decrypted
        }

        if (prunedAny) {
            val nextFile = cachedTokensFile.copy(ownerTokensByChannel = mutableCopy)
            if (tokensGuard.save(nextFile, nowMs = nowMs)) {
                cachedTokensFile = nextFile
            }
        }
        out
    }

    fun clearAllOwnerTokens(): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val nextFile = cachedTokensFile.copy(ownerTokensByChannel = emptyMap())
        val ok = tokensGuard.save(nextFile, nowMs = clock())
        if (ok) cachedTokensFile = nextFile
        ok
    }

    fun isLiked(channel: AggregatorChannel, itemId: String): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        likeKey(channel, itemId) in likesOrdered
    }

    fun setLiked(channel: AggregatorChannel, itemId: String, liked: Boolean): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val key = likeKey(channel, itemId)
        val prev = LinkedHashSet(likesOrdered)
        val changed = if (liked) {
            likesOrdered.remove(key)
            likesOrdered.add(key)
            while (likesOrdered.size > MAX_LIKES) {
                val first = likesOrdered.firstOrNull() ?: break
                likesOrdered.remove(first)
            }
            key !in prev
        } else {
            likesOrdered.remove(key)
        }
        if (!changed) return@synchronized true
        val ok = likesGuard.save(LikesFile(keys = likesOrdered.toList()), nowMs = clock())
        if (ok) {
            _likes.value = likesOrdered.toSet()
        } else {
            likesOrdered = prev
        }
        ok
    }

    fun getDraft(channel: AggregatorChannel): AggregatorPublishDraft? = synchronized(lock) {
        ensureLoadedLocked()
        draftsMap[channel]
    }

    fun saveDraft(channel: AggregatorChannel, draft: AggregatorPublishDraft?): Boolean = synchronized(lock) {
        ensureLoadedLocked()
        val prev = LinkedHashMap(draftsMap)
        if (draft == null) {
            draftsMap.remove(channel)
        } else {
            draftsMap[channel] = draft
        }
        val wireMap = draftsMap.entries.associate { (k, v) -> k.wireId to v }
        val ok = draftsGuard.save(DraftsFile(draftsByChannel = wireMap), nowMs = clock())
        if (ok) {
            _drafts.value = draftsMap.toMap()
        } else {
            draftsMap = prev
        }
        ok
    }

    fun clearDraft(channel: AggregatorChannel): Boolean = saveDraft(channel, null)

    private fun pruneExpiredChannelTokens(
        channel: AggregatorChannel,
        map: MutableMap<String, SealedOwnerTokenRecord>,
        currentWindow: String,
    ): Boolean {
        if (!channel.hasWindowReset || currentWindow.isEmpty()) return false
        var removed = false
        val iter = map.entries.iterator()
        while (iter.hasNext()) {
            if (iter.next().value.windowKey != currentWindow) {
                iter.remove()
                removed = true
            }
        }
        return removed
    }

    private fun sanitizeIdentities(state: AggregatorIdentitiesState): AggregatorIdentitiesState {
        val seen = HashSet<String>()
        val cleaned = ArrayList<AggregatorIdentityProfile>()
        for (raw in state.profiles.take(MAX_IDENTITIES)) {
            val profile = sanitizeProfile(raw)
            val empty = profile.label.isEmpty() &&
                profile.starCode.isEmpty() &&
                profile.authorName.isEmpty() &&
                profile.authorUid.isEmpty()
            if (empty || !seen.add(profile.id)) continue
            cleaned.add(profile)
        }
        val defaultId = state.defaultId?.takeIf { id -> cleaned.any { it.id == id } }
            ?: cleaned.firstOrNull()?.id
        return AggregatorIdentitiesState(profiles = cleaned, defaultId = defaultId)
    }

    private fun sanitizeProfile(raw: AggregatorIdentityProfile): AggregatorIdentityProfile {
        val star = AggregatorFormatting.normalizeStarCode(raw.starCode)
        val validStar = if (AggregatorFormatting.isValidStarCode(star)) star else ""
        val uid = raw.authorUid.trim()
        val validUid = if (AggregatorFormatting.isValidGameUid(uid)) uid else ""
        val label = clipCodePoints(raw.label.trim(), MAX_LABEL_LENGTH)
        val name = clipCodePoints(raw.authorName.trim(), MAX_AUTHOR_NAME_LENGTH)
        val id = raw.id.trim().takeIf(AggregatorListingParser::isSafeResourceId)
            ?: "id-${UUID.randomUUID().toString().take(8)}"
        return AggregatorIdentityProfile(
            id = id,
            label = label,
            starCode = validStar,
            authorName = name,
            authorUid = validUid,
        )
    }

    private fun clipCodePoints(text: String, max: Int): String {
        if (text.isEmpty() || text.codePointCount(0, text.length) <= max) return text
        return text.substring(0, text.offsetByCodePoints(0, max))
    }

    companion object {
        const val DIR_NAME: String = "aggregator_identity"
        const val IDENTITIES_FILE: String = "identities.json"
        const val TOKENS_FILE: String = "tokens.json"
        const val LIKES_FILE: String = "likes.json"
        const val DRAFTS_FILE: String = "drafts.json"
        const val MAX_IDENTITIES: Int = 20
        const val MAX_LABEL_LENGTH: Int = 20
        const val MAX_AUTHOR_NAME_LENGTH: Int = 15
        const val MAX_LIKES: Int = 2_000

        fun likeKey(channel: AggregatorChannel, itemId: String): String =
            "${channel.wireId}:${itemId.trim().take(128)}"
    }
}
