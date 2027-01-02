# Remote Control & Multi-Channel Notification Guide (5 Bots & 14 Channels)

[简体中文](../../zh/user/qqbot-guide.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Backend Setup](setup-backends.md) · [Live Calibration](calibration-guide.md) · [Local MCP Guide](mcp-guide.md) · [Changelog](../../../CHANGELOG.en.md)

PetitMeow includes **5 two-way interactive remote bots** (`QQBot`, `Telegram`, `Discord`, `KOOK`, and `WeChatClawBot`) and **14 outbound notification channels** under **Settings -> Notifications & Remote Control**. Use them to start or stop profiles remotely, check live fishing catch rates and `06:00` daily profit summaries, receive Aggregator crop-price alerts, and get instant warnings on thermal pauses or 5-minute dry spells.

> [!IMPORTANT]
> **Security & Zero-Networking Default**:
> Every bot listener and push channel is **off by default** and makes zero network requests until enabled. Tokens and secrets are encrypted via **Android Keystore** and excluded from Android cloud backups and device transfers. All interactive commands enforce constant-time sender verification (`MessageDigest.isEqual`), 10-minute `msg_id` replay deduplication, and **R1–R5 cross-task anti-crosstalk isolation** so alerts from an earlier run never leak into a new session.

---

## 1. Interactive Remote Bot Setup (5 Platforms)

### 1.1 QQ Official Bot v2 (`QQBot`)

#### Step 1: Configure QQ Open Platform

1. Sign in to [QQ Open Platform](https://q.qq.com/), create or select a bot application, and copy its **AppID** and **AppSecret**.
2. **Leave Server IP Allowlist completely empty**: Phones change public IPs whenever switching between Wi-Fi, cellular towers, or carrier NAT. Putting a fixed IP in **Server IP Allowlist** causes immediate `11298` / `40023002` rejections.
3. **Authorize your test account**:
   - Add your personal QQ number under **Sandbox / Internal Test Numbers** (keep PetitMeow's **Legacy Sandbox Domain** toggle **Off** for modern QQ Open Platform apps).
   - Add the bot as a friend in QQ, open the bot's profile card, and enable **Allow Proactive Messages**.
   - Ensure C2C / private-message event intents are enabled so the WebSocket gateway does not return `4014`.

#### Step 2: Connect & Bind Your Owner OpenID in PetitMeow

1. Open PetitMeow **Settings -> Notifications & Remote Control -> QQ Official Bot**.
2. Paste **Bot AppID**, enter **Bot AppSecret**, and tap **Save Secret** (status changes to `Encrypted & Saved`).
3. Leave **Bound Receiver OpenID** blank for a moment and turn on **DM Command Listener (WebSocket)**. Wait until status reads `Gateway: Online (/menu & remote control ready)`.
4. Send `/info` (or `/信息`) to your bot in QQ private chat. The bot replies with your `user_openid`.
5. Paste that string into **Bound Receiver OpenID** in PetitMeow.
   - **While unbound**: Every command other than `/info` returns a short binding guide and exposes zero profile, queue, or fishing details.
   - **Once bound**: Only your exact `OpenID` can query status or control tasks; any other sender is rejected with zero side effects.

#### QQ Inline Keyboard & 3-Tier Format Fallback

Sending `/menu` attaches a 3-row interactive QQ Bot API v2 command keyboard (`action.type = 2`):

- **Row 1**: `Start 1` | `Start 2` | `Start 3` (use `/start [N]` in text for profile `#4` and above)
- **Row 2**: `■ Stop Current` | `Status` | `Menu`
- **Row 3**: `Fishing Progress` | `Fishing Summary`

Most personal QQ Bot apps do not have native Markdown (`msg_type = 2`) or custom keyboard permissions approved. PetitMeow handles this automatically by incrementing `msg_seq` and stepping down across three tiers without losing the reply:

1. **Tier 1**: Native Markdown (`msg_type = 2`) + Inline Keyboard (`keyboard`)
2. **Tier 2**: Native Markdown (`msg_type = 2`) without keyboard
3. **Tier 3**: Structured Plain Text Card (`msg_type = 0`)

To skip Tier 1/2 probing altogether, switch **Message Format Mode** in QQ Bot settings from **Auto (Markdown First)** to **Plain Text Card** (or **Custom Template ID** if your bot owns an approved Markdown template).

### 1.2 WeChat ClawBot (`WeChatClawBot`)

- Pairs your device with WeChat ClawBot under **Settings -> Notifications & Remote Control -> WeChat ClawBot** for two-way session sync and WeChat push delivery.
- Accepts the same slash commands (`/menu`, `/status`, `/start [N]`, `/stop`, `/fishing`, `/summary`, `/flow`) and pushes run summaries, hourly Star Order reminders, radiant/miracle catch alerts, and 5-minute no-catch alerts directly to WeChat.

### 1.3 Telegram Bot (`Telegram`)

1. Create a bot via `@BotFather` to get your Bot Token, and obtain your numeric user/chat ID.
2. Enter the Bot Token and authorized Chat ID under **Settings -> Notifications & Remote Control -> Telegram**, then enable the command listener.
3. Uses outbound `getUpdates` long polling (no public webhook or port forwarding needed on your phone), registers slash commands automatically via `setMyCommands`, attaches `inline_keyboard` quick buttons, and folds long diagnostic excerpts inside `<blockquote expandable>`.

### 1.4 Discord Bot (`Discord`)

1. Create an application in the Discord Developer Portal, copy the **Bot Token**, enable Message Content Intent if using text commands in channels, and invite the bot to your private server (or DM it).
2. Configure the Bot Token, target channel/DM recipient, and authorized owner User ID under **Settings -> Notifications & Remote Control -> Discord**.
3. Connects over **Discord Gateway v10**, rendering semantic-color Rich Embeds, live queue progress bars, and clickable `ActionRow` control buttons.

### 1.5 KOOK Bot (`KOOK`)

1. Create a bot in the KOOK Developer Center (WebSocket mode) and copy its **Bot Token**.
2. Paste the Bot Token and authorized user/channel target under **Settings -> Notifications & Remote Control -> KOOK**.
3. Connects via WebSocket (`compress=0`) and sends `type=10` `CardMessage` layouts with `action-group` buttons, falling back automatically to `type=9` `KMarkdown` if card rendering is rejected.

---

## 2. Remote Slash Command Reference

All 5 interactive bots accept the exact same command set. Parsing ignores letter case, leading/trailing spaces, and full-width spaces, and supports both English and Chinese aliases:

### 2.1 Status, Control & Fishing Commands

| Command | Accepted Aliases | Access | What It Returns or Executes |
| :--- | :--- | :--- | :--- |
| `/info` | `/信息` | Open (returns caller's own ID only) | Sender OpenID/UserID, binding match state, PetitMeow version, and gateway health. |
| `/menu` | `/help`, `/菜单`, `/帮助` | Bound Owner | Command cheat-sheet, profile list with `[Running]` / `[Idle]` tags, and interactive quick buttons. |
| `/status` | `/状态` | Bound Owner | Active profile, elapsed time, queue progress counts (`OK` / `Failed` / `Blocked` / `Skipped` / `Retries`), current task step, virtual display & live FPS (`avg` / `P95`), latest run outcome, and today's fishing totals. |
| `/start [N]` | `/开始自动流 [N]`, `/开始任务 [N]`, `/开始 [N]` | Bound Owner | Launches the active profile (no argument) or profile `#N` (1-indexed, including custom action sequences). Rejects re-entry if a flow is already running. |
| `/stop` | `/停止自动流`, `/停止任务`, `/停止` | Bound Owner | Sends a clean stop signal to the active runner, releases all touch contacts, and reports the stop stage. |
| `/fishing` | `/progress`, `/钓鱼进度` | Bound Owner | Active or most recent fishing session: mode (Coastal / River / Inland Pond / Six-Pond / Bazaar Bridge / Fixed Spot / Auto Reel), elapsed time, casts vs catches, catch rate & hourly speed, rarity split (Gold / Purple / Normal / Radiant), rare species names, and stop reason. |
| `/summary` | `/钓鱼小结` | Bound Owner | Today's (`06:00` game day) aggregated sessions, total duration, casts/catches/rate, grouped rare species, and `loomix.fun` estimated **Direct Sell vs Fish Soup** coin profit. |

### 2.2 Profile & Queue Management Commands

Flow-editing commands are locked while a task is actively running; send `/stop` first before mutating a profile.

| Command | Accepted Aliases | What It Does |
| :--- | :--- | :--- |
| `/profiles` | `/flows`, `/方案` | Lists all saved profiles with `[Active]` / `[Running]` badges and `enabled/total` task counts. |
| `/flow [N]` | `/tasks`, `/任务流` | Lists every task `#1..#K`, its `On`/`Off` toggle state, and key options in the active profile (or profile `#N`). |
| `/switch <N>` | `/select`, `/切换方案` | Switches the active profile to `#N` and persists the selection. |
| `/enable <taskN> [flowN]` | `/启用任务` | Enables task `#taskN` in the active profile (or `#flowN`) and saves. |
| `/disable <taskN> [flowN]` | `/禁用任务` | Disables task `#taskN` in the active profile (or `#flowN`) and saves. |
| `/move <from> <to>` | `/移动任务` | Moves task `#from` to position `#to` in the active profile queue. |
| `/run <taskN>` | `/单跑任务`, `/启动任务` | Runs task `#taskN` from the active profile as a one-off job without altering saved checkboxes. |

---

## 3. Complete 14-Channel Notification Catalog

PetitMeow ships **14 real notification providers** (defined in `NotificationProviderCatalog.kt`, matching the exact display order in **Settings -> Notifications & Remote Control**). Use `CustomWebhook` if you relay messages to other self-hosted or third-party HTTP endpoints.

| # | Channel ID | Type | Format & Configuration Details |
| ---: | :--- | :--- | :--- |
| 1 | `ServerChan` | One-way Push | Supports both ServerChan Turbo (`sctapi.ftqq.com`) and ServerChan 3 (`SendKey`). Formats fishing stats as compact GFM Markdown tables with zero raw HTML. |
| 2 | `Telegram` | Two-way Bot & Push | Bot API push + optional `getUpdates` interactive command listener (`inline_keyboard` & `<blockquote expandable>`). |
| 3 | `Discord` | Two-way Bot & Push | Bot token push + optional Gateway v10 listener with semantic-color Rich Embeds and `ActionRow` buttons. |
| 4 | `DingTalk` | One-way Push | Custom group robot webhook (optional HMAC-SHA256 secret signing); preserves the unescaped `[MaaFwApp]` keyword prefix and `"  \n"` Markdown line breaks. |
| 5 | `KOOK` | Two-way Bot & Push | Bot API push + optional WebSocket (`compress=0`) command listener using `CardMessage` / `KMarkdown`. |
| 6 | `Discord Webhook` | One-way Push | Standalone channel webhook URL delivery (no bot application or Gateway connection required). |
| 7 | `SMTP` | One-way Email | Direct SMTP/SMTPS submission delivering responsive HTML summary cards, CID-embedded UID-masked screenshots, and a `text/plain` fallback part. |
| 8 | `Bark` | One-way iOS Push | JSON `POST /push` supporting custom server URLs, device key, `title`, `subtitle`, `body`, `group`, and interruption `level`. |
| 9 | `Qmsg` | One-way QQ Push | Legacy Qmsg HTTP push endpoint for quick one-way QQ notices. |
| 10 | `QmsgV3` | One-way QQ Push | Qmsg v3 endpoint with updated token/key payload format. |
| 11 | `Gotify` | One-way Self-Hosted | Self-hosted Gotify server URL + App Token with GFM Markdown extras enabled. |
| 12 | `CustomWebhook` | One-way Generic HTTP | Custom `POST` webhook with templated JSON headers and body variables for Home Assistant, n8n, or third-party relays. |
| 13 | `QQBot` | Two-way Bot & Push | QQ Official Bot API v2 proactive C2C push + WebSocket command listener with 3-tier Markdown/Plain-Text degradation. |
| 14 | `WeChatClawBot` | Two-way Bot & Push | WeChat ClawBot push and bidirectional remote command sync. |

### Supported Alert Events

You can toggle individual alert types per workflow:

- **Queue Completion & Failure Summaries**: Final task breakdown (`OK` / `Failed` / `Blocked`), elapsed duration, primary error hint, and UID-masked failure snapshot (on supported image-capable channels).
- **Hourly Star Order Reminders**: Periodic reminders to check refreshed Star Orders outside your configured DND windows.
- **Radiant Catch & Miracle Feast Alerts**: Fired when OCR/vision records a radiant creature catch or a Miracle Feast dish.
- **5-Minute No-Catch Warning**: Triggered by `PondFish_NoCatchNotify` / `SixPond_NoCatchNotify` / `CoastalFish_NoCatchStopMin` when patrol fishing stalls without catches (automatically excluding pause, reconnect, and unstuck time).
- **Thermal Guard Pause & Aggregator Price Alerts**: Notifies you when Smart Thermal Guard pauses execution at `45°C`, or when a manual/triggered check in **Aggregator Plaza -> Price Alerts** hits your target crop price.

---

## 4. Troubleshooting Remote Control & Push

| Error / Symptom | Root Cause | Exact Fix |
| :--- | :--- | :--- |
| **`11298` or `40023002`** (QQ Bot IP blocked) | Fixed IP entries exist in QQ Open Platform's **Server IP Allowlist**, and your phone's IP changed. | Log in to [q.qq.com](https://q.qq.com/), clear **Server IP Allowlist** completely, save, and tap **Reconnect** in PetitMeow. |
| **`4014`** (Disallowed Intents) | Your QQ Bot app has not enabled C2C / group message event intents. | Enable private/group message intents in QQ Open Platform -> Bot Events, then reconnect the WebSocket listener. |
| **`4914` / `4915`** (Auto-reconnect stopped) | `4914`: Bot is restricted to sandbox/offline state; `4915`: Bot was suspended on QQ Open Platform. | Add your QQ account to **Internal Test Numbers** (for `4914`) or check platform review notices in QQ Open Platform. |
| **`40054013`** (Proactive message rejected) | Receiver has not friended the QQ Bot or has not enabled proactive DMs. | Add the bot as a friend in QQ, open its profile card, and toggle on **Allow Proactive Messages**. |
| **Replies arrive as plain text with no buttons** | Personal QQ Bot accounts usually lack custom `keyboard` and native `msg_type = 2` approval. | Normal 3-tier fallback behavior. Set **Message Format Mode** to **Plain Text Card** to skip Tier 1/2 retries; all text commands (`/start 1`, `/stop`, `/status`) work identically. |
| **Gateway drops when the phone screen locks** | OEM battery killer suspended the WebSocket foreground service, or Android 14+ denied background FGS start. | Set PetitMeow battery usage to **Unrestricted**, enable **Autostart** (see [Backend Setup Guide](setup-backends.md#5-oem-background-keep-alive--game-booster-pitfalls)), and reopen PetitMeow once to restart `qqbot_fgs` cleanly. |
| **DingTalk webhook returns keyword mismatch** | Your DingTalk custom robot uses keyword security without `[MaaFwApp]` (or HMAC signing is misconfigured). | Add `MaaFwApp` to the DingTalk robot's allowed keywords, or switch the robot to HMAC-SHA256 signing secret mode. |
