# 第三方组件与上游许可声明（THIRD_PARTY_NOTICES）

**PetitMeow（星布喵）** 是基于电脑版 **MaaPetit**（`architect9331/MaaPetit`）与 **MaaFwApp**（`Aliothmoon/MaaFwApp`）二次开发的独立开源项目，整体源码采用 **[AGPL-3.0-only](LICENSE)** 许可发布。本项目与 **Aliothmoon**（`MaaFwApp`）、**architect9331**（`MaaPetit`）、**mywen35-beep**（`XXB`）及游戏版权方均无隶属或官方合作关系。

第三方代码、图像模板、数据清单与模型文件各自保留原作者的版权与原始许可。以下清单基于当前仓库实测文件整理，不替代对应许可证全文。

---

## 1. 上游与核心依赖组件

| 组件 | 上游仓库 / 版本 | 许可证 | 许可文件 | 用途说明 |
| :--- | :--- | :--- | :--- | :--- |
| **MaaFwApp** | [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) | `AGPL-3.0-only` | [LICENSE](LICENSE) · [licenses/MaaFwApp-AGPL-3.0.txt](licenses/MaaFwApp-AGPL-3.0.txt) | Android 宿主客户端基础框架（本项目在此基础上独立二开：默认关闭遥测与截图上报且全量本地脱敏、新增无障碍后端、三层资源覆写、多服包名选择与实机校准） |
| **MaaPetit** | [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) | `AGPL-3.0-only` | [LICENSE](LICENSE) | 进服启动状态机、日常领奖、钓鱼与多光照水域分割、海岸赶海巡逻、信标寻路、白线砍树/标定铺路/鱼塘钓鱼与常驻探索辅助等算法参考；原版 ONNX 模型（`fish_det.onnx`、`reticle_cls.onnx`、`coastal_seg.onnx`、`inland_seg_v7.onnx`、`chop_tile_seg.onnx`、`chop_viewgen_seg.onnx`、`beach_seg.onnx`、`beachcombing_det.onnx`、`beachcombing_det_crop.onnx`）及全套 9 项静态 QDQ U8S8 INT8 量化衍生变体（`*_int8.onnx`，均为 `AGPL-3.0-only`）、37 张无键帽图像模板与 `redeem_codes.json` 内置兑换码清单来源 |
| **XXB** | [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB)（2026-12-05 `main` 分支） | `GPL-3.0-only` | [LICENSE](LICENSE) | 咬钩图标模板（`bite_icon.png`）与鱼线变红防断线思路（早期版本曾选用可选模型 `fish_n_640.onnx`，现已由 `fish_det` v8 FP16-B/INT8 替代并从资源包移除；与本项目 AGPL-3.0-only 第 13 条兼容） |
| **MaaFramework** | [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework) `v6.0.0`（`arm64-v8a` / `x86_64`） | `LGPL-3.0-only` | [licenses/MaaFramework-LGPL-3.0.md](licenses/MaaFramework-LGPL-3.0.md) | 图像识别与自动化核心运行时、Native Controller、Custom Controller、AgentServer 与内置 OCR / ONNX 推理 |
| **MaaCommonAssets** | [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets/tree/dabcd4681ac990dc4361de26416d986abd80e4aa/OCR/ppocr_v6/small)（`dabcd4681ac990dc4361de26416d986abd80e4aa`） | `MIT` | [licenses/MaaCommonAssets-MIT.txt](licenses/MaaCommonAssets-MIT.txt) | 预打包 `PP-OCRv6 small` ONNX 模型与字典分发 |
| **PaddleOCR** | [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR) | `Apache-2.0` | [licenses/PaddleOCR-Apache-2.0.txt](licenses/PaddleOCR-Apache-2.0.txt) | `PP-OCRv6 small` 模型上游权重与词典来源 |
| **ONNX Runtime C API Header** | [microsoft/onnxruntime](https://github.com/microsoft/onnxruntime) `v1.17.3` (`onnxruntime_c_api.h`) | `MIT` | [licenses/OnnxRuntime-MIT.txt](licenses/OnnxRuntime-MIT.txt) | 仅作为 C++ Agent 动态调用运行时 `libonnxruntime.so`（`GetApi(17)`）的 ABI 头文件声明 |
| **sentry-android-core** | [getsentry/sentry-java](https://github.com/getsentry/sentry-java) `8.58.0` | `MIT` | [licenses/Sentry-MIT.txt](licenses/Sentry-MIT.txt) | 可选匿名崩溃与脱敏失败诊断上报 SDK（默认关闭 opt-in，禁用 `auto-init`，默认零截图与零附件；仅在额外单独开启二级故障截图开关后附带最多 1 张涂黑右下角 UID 且 `<= 250 KiB` 的 JPEG，兼容自建 GlitchTip；与 `AGPL-3.0-only` 兼容） |
| **种星手帐（loomix.fun）** | [loomix.fun](https://loomix.fun)（数据集 `20261208-g1.0.0-f43-r001` / 游戏版本 `1.0.0`） | `CC BY-NC-SA 4.0` | [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/) | 离线渔获收益测算使用的纯数值水生鱼种 1/2/3 星碎钱回收价与时鱼汤入锅标记（仅提取纯数值至 `app/src/main/assets/data/fish_prices.json`，零图片、零图标、零学名与描述文案；独立于程序源码 `AGPL-3.0-only`，本数据表及其修改仅限非商业用途并须以相同 `CC BY-NC-SA 4.0` 协议共享） |
| **星布谷地 BWIKI / gameta.gg** | [wiki.biligame.com/xbgd](https://wiki.biligame.com/xbgd/) · [gameta.gg](https://gameta.gg)（经 `MaaPetit` 整理） | 归相应权利人所有 | — | 图鉴/鱼类/菜谱/花卉展示用的名称索引与元数据（`app/src/main/assets/data/wiki_icons.json` 映射指向星布谷地 BWIKI 公开图片，生物体长/描述/高亮提示与 `cooking_details.json` 菜谱详情整理自上游 `MaaPetit` / BWIKI / `gameta.gg`）；仅运行时按需缓存至应用临时目录，不打包分发游戏原图二进制，权利归相应权利人所有 |

> 注：上游 `MaaPetit` 桌面客户端使用的 `MistEO/MXU` **未被** PetitMeow 引入，因此本仓库未复制 `MXU-AGPL-3.0.txt`。

---

## 2. 模型、数据清单与图标实测校验值（SHA-256）

以下路径均相对仓库 `resource/`（即解包后的 `<piRoot>` 根目录）：

| 路径（相对 `<piRoot>`） | 角色 | 是否必需 | 体积（Bytes） | SHA-256（小写） | 来源与许可 |
| :--- | :--- | :---: | ---: | :--- | :--- |
| `resource/model/ocr/det.onnx` | PP-OCRv6 文本检测（FP16-B 权重） | 是（OCR） | `4999074` | `6c19d45f5fd232647dca91ec4452ad6ca9470939b28aab0ae5189e9b174f4b72` | MaaCommonAssets (`MIT`) / PaddleOCR (`Apache-2.0`) |
| `resource/model/ocr/rec.onnx` | PP-OCRv6 文本识别（FP16-B 权重） | 是（OCR） | `10667565` | `6482e1316d2e6dc2f4ced622cbd4207b5e7b7bd227d8803731c3391c15dc5dd1` | MaaCommonAssets (`MIT`) / PaddleOCR (`Apache-2.0`) |
| `resource/model/ocr/keys.txt` | PP-OCRv6 字典 | 是（OCR） | `74947` | `b5f2bfe2bdd9448429e3e82b51c789775d9b42f2403d082b00662eb77e401c5d` | MaaCommonAssets (`MIT`) / PaddleOCR (`Apache-2.0`) |
| `resource/model/detect/fishing/fish_det.onnx` | 鱼影/金鱼主检测高精度扩展模型（640×384 YOLOv8n v8 多光照与温泉水体增强 `fish_hs_v3_last`，Opset 13 + FP16-B） | 否（可选） | `6427764` | `5e11d4245fb4bee2f507aa5fd2cfa7443f6ba63bc40c79bc1beb8b3ea4466880` | `architect9331/MaaPetit` `c10cfce` PR #1339（`AGPL-3.0-only`） |
| `resource/model/detect/fishing/fish_det_int8.onnx` | 鱼影/金鱼检测主力 INT8 量化模型（640×384，基于上游 `263e0298` `fish_det.onnx` v9 clean COCO retrain 静态 QDQ U8S8 INT8） | 否（可选） | `3917153` | `53c49e78eb01198fc8d890dc70ecc26c11d0fe3b3c66e707d9b4618af2cebe41` | 基于 `architect9331/MaaPetit` `263e0298` `fish_det.onnx` v9 量化衍生（`AGPL-3.0-only`） |
| `resource/model/coastal/reticle_cls.onnx` | 抛竿圈四分类模型（96×96 `none/miss/solid/red`，原版 ONNX） | 否（可选） | `224536` | `e7160369df2fa05b7ab35d74a36c7e89321011c8842ce7de990cca0caf87911a` | `architect9331/MaaPetit` `a326d64`（`AGPL-3.0-only`） |
| `resource/model/coastal/reticle_cls_int8.onnx` | 抛竿圈四分类 INT8 量化模型（96×96，静态 QDQ U8S8 INT8） | 否（可选） | `71470` | `9d29301b754903065342d51cd3aea6b03166866b82d64ea13a9b6c6f4d35b4f5` | 基于 `architect9331/MaaPetit` `reticle_cls.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/model/coastal/coastal_seg.onnx` | 海岸水体与木码头语义分割模型（320×192 MobileNetV2-FPN，原版 ONNX） | 否（可选） | `7650710` | `b49ca26a2c0bbe6cb72040467c52f22e1eeb0f78a113aa0fa7bdf8985c109d5f` | `architect9331/MaaPetit` `3754c25`（`AGPL-3.0-only`） |
| `resource/model/coastal/coastal_seg_int8.onnx` | 海岸水体与木码头语义分割 INT8 量化模型（320×192，静态 QDQ U8S8 INT8） | 否（可选） | `2349824` | `e892fec5114fe69ededc9483cef19c0e16b06e8e40056c3aef0ef72385ad77b5` | 基于 `architect9331/MaaPetit` `coastal_seg.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/model/inland/inland_seg_v7.onnx` | 内陆水域、白线与耕种土路 4 类多光照与温泉水体增强高精度扩展模型（480×288 `inland_seg_v8_hotspring_v2`，沿用 `inland_seg_v7.onnx` 路径，FP16-B ONNX） | 否（可选） | `3829480` | `ea15a4acfde20050cbb49e736059c69b9bb3a937053ce3409657a81968b55670` | `architect9331/MaaPetit` `c10cfce` PR #1339（`AGPL-3.0-only`） |
| `resource/model/inland/inland_seg_v7_int8.onnx` | 内陆水域、白线与耕种土路 4 类多光照增强主力 INT8 量化模型（480×288，基于上游 `dae0e55` PR #1199 内陆分割 v7 clean retrain 静态 QDQ U8S8 INT8） | 否（可选） | `2978127` | `f830fc47a1aa6d092f48f300c4dd5a288fe6a5265710af4569a1a0ea5b27852c` | 基于 `architect9331/MaaPetit` `dae0e55` PR #1199 内陆分割 v7 量化衍生（`AGPL-3.0-only`） |
| `resource/model/tree/chop_tile_seg.onnx` | 自动砍树专用砍树点（沙土砖）与耕种土路 3 类语义分割模型（480×288 v2，FP16-B ONNX） | 否（可选） | `3829161` | `76b54fd07d8d5092e3a33a87600ca4665e46419e639f5da70057b64cb5a63442` | `architect9331/MaaPetit` `chop_tile_seg.onnx` v2（`AGPL-3.0-only`） |
| `resource/model/tree/chop_tile_seg_int8.onnx` | 自动砍树专用砍树点 3 类语义分割 INT8 量化模型（480×288 v2，静态 QDQ U8S8 INT8） | 否（可选） | `2977273` | `6f75f866e514e0336cdca8cfd976a7c59f21c3a63c4f45ba1b327564fdd6bc6a` | 基于 `chop_tile_seg.onnx` v2 量化衍生（`AGPL-3.0-only`） |
| `resource/model/tree/chop_viewgen_seg.onnx` | 自动砍树低视角五类语义分割模型（480×288 白线/内陆水/耕地/砍树点，FP16-B ONNX） | 否（可选） | `3829564` | `d36d57553f5981cb338d202e7e37e66a2df9ebcebf853908b3593d6c9102d39c` | `architect9331/MaaPetit` PR #787（`AGPL-3.0-only`） |
| `resource/model/tree/chop_viewgen_seg_int8.onnx` | 自动砍树低视角五类语义分割 INT8 量化模型（480×288，静态 QDQ U8S8 INT8） | 否（可选） | `2978104` | `9a938af0ebe0fe875e544c62be3642ad8910c5c429e44f8c91f3f2b23991036e` | 基于 `chop_viewgen_seg.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/model/coastal/beach_seg.onnx` | 沙滩与浅滩 4 类语义分割模型（320×192，FP32 ONNX） | 否（可选） | `8089795` | `50dc48b57f81d57138813bea80922cb1d0f07a0584526be7b137ac5f62ba058d` | `architect9331/MaaPetit` 上游权重（`AGPL-3.0-only`） |
| `resource/model/coastal/beach_seg_int8.onnx` | 沙滩与浅滩语义分割 INT8 量化模型（320×192，静态 QDQ U8S8 INT8） | 否（可选） | `2463175` | `4df0e8a2f24eff757ff99b40937dea6a356bcfdc69db7923a2ea0e36304d9a57` | 基于 `beach_seg.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/model/detect/beachcombing/beachcombing_det.onnx` | 赶海全图 15 类目标检测模型（FP16 权重 ONNX） | 否（可选） | `6424825` | `f32a6ebf15c9699246c1ba66f61442c32bce72b9e7b28111a8433689bd98ab5d` | `architect9331/MaaPetit` 上游权重（`AGPL-3.0-only`） |
| `resource/model/detect/beachcombing/beachcombing_det_int8.onnx` | 赶海全图 15 类目标检测 INT8 量化模型（静态 QDQ U8S8 INT8） | 否（可选） | `3985498` | `892de00a320585c505fad63489396930959ebb066b1d53facde50ddf300ae1a1` | 基于 `beachcombing_det.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/model/detect/beachcombing/beachcombing_det_crop.onnx` | 赶海局部裁窗复核检测模型（512×512 裁窗，FP16 权重 ONNX） | 否（可选） | `6347959` | `d750c9553f526627e0697801fbb112003ca426bd9b2aef34ea64975c1d951af2` | `architect9331/MaaPetit` 上游权重（`AGPL-3.0-only`） |
| `resource/model/detect/beachcombing/beachcombing_det_crop_int8.onnx` | 赶海局部裁窗复核检测 INT8 量化模型（静态 QDQ U8S8 INT8） | 否（可选） | `3831738` | `98b0ebdaeb59eb239e54ebcfc2ffbbc4b21ad92bd8835f10eb4f90f4d241d197` | 基于 `beachcombing_det_crop.onnx` 量化衍生（`AGPL-3.0-only`） |
| `resource/data/redeem_codes.json` | 内置公测兑换码清单（11 项，更新于 `2026-12-04`） | 是（兑换任务） | `235` | `d5548256f305be9e16d9627c19ee8bcf07a146cc7c8691050d48a96f7909a9bf` | 只读复制自 `architect9331/MaaPetit` `resource/data/redeem_codes.json`（`AGPL-3.0-only`，仅本地离线读取） |
| `resource/data/cuisine_recipes.json` | 烹饪食谱与食材配比清单（165 道菜谱，更新于 `2026-12-16`） | 是（烹饪计划） | `124423` | `e9c2b293fcac3616af6a21e4532a0f2c0cee8a46f9d80a2470ffbe096c7811c2` | 只读复制自 `architect9331/MaaPetit` `resource/data/cuisine_recipes.json`（`AGPL-3.0-only`，仅本地离线读取） |
| `resource/data/cuisine_unlocks.json` | 烹饪食谱解锁条件表（146 项，更新于 `2026-12-16`） | 是（烹饪计划） | `6175` | `299c9d1218ac220dd64fa2d8fdb10cabbe966b1743ca10ae64ffda09479500a5` | 只读复制自 `architect9331/MaaPetit` `resource/data/cuisine_unlocks.json`（`AGPL-3.0-only`，仅本地离线读取） |
| `resource/icon.png` | 默认应用与 PI 图标 | 否 | `48288` | `a165ada5fa0f477d34ba380c868b5f4a2804921ddb6101bbf8aed34a6194a991` | 本项目手绘粗蜡笔风缇卡图标（保留《星布谷地》原角色及相关权利人权益） |
| `app/src/main/assets/data/fish_prices.json` | 离线渔获收益估算纯数值鱼价表（139 种水生生物 1/2/3 星碎钱回收价与时鱼汤标记，APK 内置资产） | 否（收益估算） | `11591` | `a70647fb0058c61ef5aded25b9b8cbb0a3b87620ca9086152adb56fd2bd7ddc5` | 仅提取自种星手帐 [loomix.fun](https://loomix.fun) `20261208-g1.0.0-f43-r001` 纯数值字段（`CC BY-NC-SA 4.0`，独立于程序源码 `AGPL-3.0-only`，仅限非商用并同协议共享） |

---

## 3. 图像模板来源与剔除清单

### 3.1 已复用的 37 张无 PC 键帽模板

以下 **37 张** 模板只读复制自 `architect9331/MaaPetit` 的 `resource/image/`（其中 `fishing/bite_icon.png` 上游源自 `mywen35-beep/XXB` 并按 `1280×720` 等比缩放），均不含 PC 键盘键帽图案，仅用于界面图像识别：

- **`dialogue/`（4 张）**：`bubble_quote.png`、`continue_cream.png`、`continue_dots.png`、`continue_gold.png`
- **`exploration/`（10 张）**：`bug_catch_icon.png`、`cook_reward_continue.png`、`cook_reward_title.png`、`cook_showcase_leaves.png`、`cook_skip_icon.png`、`food_empty.png`、`food_no_stamina.png`、`food_zero_mask.png`、`pickup_text.png`、`tongs_catch_icon.png`
- **`fishing/`（5 张）**：`bite_icon.png`、`cast_bobber_hit.png`、`cast_bobber_miss.png`、`rod_action_icon.png`、`wheel_rod_icon.png`
- **`nav/`（2 张）**：`beacon_bullseye.png`、`npc_aisashani.png`
- **`rhythm/`（11 张）**：`banner_listen.png`、`banner_play.png`、`host_a.png`、`host_a_on.png`、`host_d.png`、`host_d_on.png`、`host_idle_1.png`、`host_idle_2.png`、`host_w.png`、`host_w_in.png`、`host_w_on.png`
- **`ui/`（5 张）**：`close_x.png`、`gift_badge.png`、`phone_mail.png`、`phone_settings.png`、`settings_account.png`

### 3.2 严格排除的文件（5 个）

Android 端不存在 PC 键盘键帽提示，以下 **4 张含 PC 键帽的模板** 与 **1 个无效占位文件** 已被排除，且在打包脚本 `scripts/build-resource-pack.ps1` 中强制拦截：

- `fishing/tool_tab.png`（含 `Tab` 键帽）
- `exploration/food_z_key.png`（含 `[Z]` 键帽）
- `exploration/interact_f.png`（含 `[F]` 键帽）
- `exploration/cook_skip_esc.png`（含 `[Esc]` 键帽）
- `empty.png`（1 字节无效占位文件）

---

## 4. 游戏素材与商标声明

《星布谷地》（*Petit Planet*）的名称、界面截图、图标及相关美术资源的知识产权归其各自权利人所有。本仓库包含的局部识别模板与公开公测兑换码清单仅用于合法的个人辅助图像匹配与离线便利输入，不构成对任何游戏资产的权利主张。如涉及权利异议，请通过仓库 Issues 联系处理。
