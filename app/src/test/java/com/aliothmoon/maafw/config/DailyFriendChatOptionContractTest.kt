package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.HotfixRuntimeCapabilities
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.PetitTaskDependencyRegistry
import com.aliothmoon.maafw.ui.options.hasOptionHelpDialog
import com.aliothmoon.maafw.ui.options.optionHelpDialogSpec
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class DailyFriendChatOptionContractTest {

    private fun repoPiRoot(): File {
        val candidates = listOf(File("resource"), File("../resource"))
        return candidates.first { File(it, "interface.json").isFile }
    }

    private fun resolveFriendChatOptions(
        def: com.aliothmoon.maafw.domain.ProjectDefinition,
        optionValues: Map<String, OptionValue>,
    ): List<OptionEditorState> {
        val cfgId = RunConfigurationId("cfg-friend-chat")
        val userCfg = UserConfiguration(
            initialized = true,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "每日好友聊天测试",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "PetitDailyFriendChat",
                            enabled = true,
                            optionValues = optionValues,
                            instanceId = "t-friend-chat",
                        ),
                    ),
                ),
            ),
            activeConfigurationId = cfgId,
        )
        val session = ConfigurationResolver.resolve(def, userCfg)
        return checkNotNull(session.activeConfiguration).tasks.single().options
    }

    @Test
    fun dailyFriendChatTaskRegistersWorldDependencyCapabilityAndHelpDialog() {
        assertTrue(
            "PetitDailyFriendChat" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS,
        )
        val dep = PetitTaskDependencyRegistry.resolve("PetitDailyFriendChat")
        assertTrue(dep.requiresWorldReady)

        assertTrue(hasOptionHelpDialog("FriendChat_FilterEnabled"))
        val spec = optionHelpDialogSpec("FriendChat_FilterEnabled")
        assertNotNull(spec)
        assertEquals(R.string.option_friend_chat_filter_help_title, spec!!.titleRes)
        assertEquals(R.string.option_friend_chat_filter_help_cd, spec.contentDescriptionRes)
        assertFalse(hasOptionHelpDialog("FriendChat_EmojiMode"))
    }

    @Test
    fun dailyFriendChatOptionsConditionallyRevealFilterAndFixedEmojiChildren() {
        val loaded = ProjectLoader(DirectoryProjectSource(repoPiRoot())).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition

        val task = checkNotNull(def.task("PetitDailyFriendChat"))
        assertEquals(listOf("FriendChat_FilterEnabled", "FriendChat_EmojiMode"), task.optionNames)

        // 默认态：筛选关闭（不展示黑白名单子项），表情为随机（不展示固定表情列表）。
        val defaultStates = resolveFriendChatOptions(def, emptyMap())
        val defaultFilter = defaultStates.first { it.name == "FriendChat_FilterEnabled" }
        assertEquals("off", defaultFilter.activeCases.single().name)
        assertTrue(defaultFilter.activeCases.single().children.isEmpty())
        assertTrue(defaultFilter.description.orEmpty().contains("默认关闭"))
        assertTrue(defaultFilter.description.orEmpty().contains("白名单"))
        assertTrue(defaultFilter.description.orEmpty().contains("黑名单"))

        val defaultEmoji = defaultStates.first { it.name == "FriendChat_EmojiMode" }
        assertEquals("random", defaultEmoji.activeCases.single().name)
        assertTrue(defaultEmoji.activeCases.single().children.isEmpty())

        // 开启筛选 + 切固定表情 + 切自定义排/列 -> 完整展开所有子配置。
        val enabledStates = resolveFriendChatOptions(
            def,
            mapOf(
                "FriendChat_FilterEnabled" to OptionValue.SingleCase("on"),
                "FriendChat_EmojiMode" to OptionValue.SingleCase("fixed"),
                "FriendChat_FixedEmoji" to OptionValue.SingleCase("custom"),
            ),
        )
        val enabledFilter = enabledStates.first { it.name == "FriendChat_FilterEnabled" }
        assertEquals(
            listOf("FriendChat_FilterMode", "FriendChat_FilterNames"),
            enabledFilter.activeCases.single().children.map { it.name },
        )

        val fixedEmojiParent = enabledStates.first { it.name == "FriendChat_EmojiMode" }
        val fixedEmojiSelect = fixedEmojiParent.activeCases.single().children.single()
        assertEquals("FriendChat_FixedEmoji", fixedEmojiSelect.name)
        // 全部 5 排 24 个实机标定表情 + 1 个自定义排/列分支 = 25 个选项
        assertEquals(25, fixedEmojiSelect.cases.size)
        val customPosChild = fixedEmojiSelect.activeCases.single().children.single()
        assertEquals("FriendChat_CustomEmojiPos", customPosChild.name)
        val customPosDef = def.options["FriendChat_CustomEmojiPos"] as OptionDefinition.Input
        assertEquals(listOf("emoji_row", "emoji_col"), customPosDef.fields.map { it.name })
    }
}
