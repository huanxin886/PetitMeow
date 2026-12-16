# QQ Official Bot Remote Control & Multi-Channel Notification Guide

This guide explains how to set up the **QQ Official Bot (API v2)** in **PetitMeow** for interactive DM menus, Inline Keyboard quick buttons, safe remote task start/stop, live fishing progress & daily summaries, and unified multi-channel notification formatting.

---

## 1. Prerequisites (QQ Open Platform)

1. Sign in to [QQ Open Platform](https://q.qq.com/), open your bot application, and obtain your **AppID** and **AppSecret**.
2. **Important Mobile Rule (Keep IP Allowlist Empty)**:
   - Leave **Server IP Allowlist** empty in QQ Open Platform. Setting fixed IPs causes `11298` / `40023002` errors whenever your phone switches between Wi-Fi and mobile data.
3. **Test Access & Proactive Messaging**:
   - Add your QQ account under **Internal Test Numbers**;
   - Open the bot profile card in mobile or desktop QQ and enable **Allow Proactive Messages**.
4. In PetitMeow, go to **Settings -> Notifications -> QQ Official Bot**:
   - Enter **AppID**;
   - Enter **AppSecret** and tap **Save Secret** (encrypted locally via Android Keystore, never stored in plaintext);
   - Enable **DM Command Listener (WebSocket)** and wait until status shows Online.

---

## 2. Binding Your Owner OpenID (Security & Auth)

Except `/info` (`/信息`) for onboarding, every status, menu, remote start/stop, and fishing command enforces constant-time `MessageDigest.isEqual(ownerOpenId, senderOpenId)`:

1. DM `/info` (or `/信息`) to your bot to receive your personal `user_openid`.
2. Copy that `OpenID` and paste it into **Bound Receiver OpenID** in PetitMeow.
3. **Unbound Owner Reminder**: While Bound Receiver OpenID is empty, any DM (including plain text or commands) receives a polite binding guide with a `/info` quick button while leaking **zero** profile, task, or fishing data.
4. **Unauthorized Isolation**: Once bound, any other account sending privileged commands or tapping quick buttons is politely refused with zero data leakage and zero side effects.

---

## 3. Command Reference

All commands ignore leading/trailing whitespace, letter case, and full-width spaces, and support both English and Chinese aliases:

| Command | Aliases | Access | Description |
| --- | --- | --- | --- |
| `/info` | `/信息` | Open (returns sender's own OpenID only) | Shows your OpenID, binding status, App version, and gateway state |
| `/menu` | `/help`, `/菜单`, `/帮助` | Bound Owner Only | Lists all commands, executable profiles with `[Running]` / `[Idle]` tags, and 3-row quick buttons |
| `/status` | `/状态` | Bound Owner Only | Shows live queue progress bar, current task, virtual display/FPS health, latest run, and today's fishing |
| `/start [N]` | `/开始自动流 [N]`, `/开始任务 [N]`, `/开始 [N]` | Bound Owner Only | Starts the active profile (no arg) or 1-based profile `#N`; refuses re-entry if a task is already running |
| `/stop` | `/停止自动流`, `/停止任务`, `/停止` | Bound Owner Only | Dispatches a safe stop signal with current profile/stage summary; replies cleanly when idle |
| `/fishing` | `/progress`, `/钓鱼进度` | Bound Owner Only | Shows active or latest fishing session mode, elapsed time, casts/catches, rate/speed, rarity counts, rare species, stop reason, and unidentified catch notice |
| `/summary` | `/钓鱼小结` | Bound Owner Only | Shows today's (06:00 game day) sessions, duration, casts/catches/rate, grouped rare species, estimated profit, and unidentified catch notice |

---

## 4. Inline Keyboard & 3-Tier Seamless Degradation

`/menu` attaches a 3-row QQ Bot API v2 command keyboard (`action.type = 2`, tapping sends the command text through the same constant-time auth and 10-minute `msg_id` deduplication pipeline):

- **Row 1**: Quick start for the first 3 profiles (`Start 1` | `Start 2` | `Start 3`; profiles beyond `#3` can be started with `/start [N]`)
- **Row 2**: `■ Stop Current` | `Status` | `Menu`
- **Row 3**: `Fishing Progress` | `Fishing Summary`

### 3-Tier Automatic Degradation

Many standard QQ Bot accounts do not have custom keyboard or native Markdown permissions enabled. The client automatically increments `msg_seq` and degrades seamlessly without dropping replies:

1. **Tier 1**: `msg_type = 2` (Native Markdown) + `keyboard` (Inline Keyboard)
2. **Tier 2**: On keyboard rejection, strips `keyboard` and retries `msg_type = 2` (Markdown only)
3. **Tier 3**: On Markdown rejection, retries `msg_type = 0` (Structured Plain Text Card)

> Selecting **Plain Text Card** in settings sends `msg_type = 0` directly without attaching keyboard or Markdown fields.

---

## 5. Task Flow Commands & Multi-Channel Interactive Control

In addition to QQ Official Bot, **Telegram Bot** (`getUpdates` long polling + `inline_keyboard` callbacks + `<blockquote expandable>`), **Discord Bot** (Gateway v10 + Rich Embeds + ActionRow buttons), and **KOOK Bot** (WebSocket `compress=0` + `type=10` CardMessage `action-group` buttons) share the same remote command engine and constant-time authorization (all listeners default OFF for zero silent networking):

| Command | Aliases | Description |
| :--- | :--- | :--- |
| `/profiles` | `/flows`, `/方案` | List all profiles with active/running badge and enabled task counts |
| `/flow [N]` | `/tasks`, `/任务流` | Inspect tasks, enabled flags, and key options in active or `#N` profile |
| `/switch <N>` | `/select`, `/切换方案` | Switch the active profile (blocked while running) |
| `/enable <taskN> [flowN]` | `/启用任务` | Enable a task and persist (blocked while running) |
| `/disable <taskN> [flowN]` | `/禁用任务` | Disable a task and persist (blocked while running) |
| `/move <from> <to>` | `/移动任务` | Reorder a task in the flow (blocked while running) |
| `/run <taskN>` | `/单跑任务`, `/启动任务` | Run a single task from the active flow without mutating saved config |

### Channel-Native Formatting

- **QQ Official Bot**: Native Markdown + 3-row Inline Keyboard with 3-tier automatic degradation.
- **Telegram**: HTML mode with `<blockquote expandable>` for long logs/lists, `inline_keyboard`, and `setMyCommands`.
- **Discord (Bot / Webhook)**: Rich Embeds with semantic color sidebar, progress bar, and ActionRow buttons.
- **KOOK**: `type=10` CardMessage with progress bar and `action-group` buttons (fallback to `type=9` KMarkdown).
- **ServerChan (Turbo / 3) & Gotify**: GFM Markdown with compact fishing stats tables (strictly zero raw HTML in ServerChan).
- **DingTalk**: Preserves unescaped `[MaaFwApp]` keyword prefix and `"  \n"` line breaks.
- **Bark**: POST `/push` JSON with `title`, `subtitle`, `body`, `group`, and `level`.
- **SMTP Email**: Responsive HTML card (with visual progress bar and CID screenshot) + plain-text fallback.
- **Qmsg / QmsgV3**: Clean structured plain text with zero raw Markdown syntax.

---

## 6. Troubleshooting

- **`11298` / `40023002` (IP Allowlist)**: Clear the Server IP Allowlist in QQ Open Platform.
- **`4014` (Disallowed Intents)**: Verify C2C/group message event intents are enabled in QQ Open Platform.
- **`40054013` (Proactive Rejected)**: Enable Allow Proactive Messages on the bot profile card in QQ.
- **No Buttons Displayed**: Your bot account lacks custom keyboard permission; automatic degradation delivered Markdown/plain text, and text commands work identically.
