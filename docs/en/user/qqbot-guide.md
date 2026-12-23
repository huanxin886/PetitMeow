# Remote Control & Multi-Channel Notification Guide (QQ Bot / WeChat ClawBot / 14 Channels)

[简体中文](../../zh/user/qqbot-guide.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Backend Setup](setup-backends.md) · [Changelog](../../../CHANGELOG.en.md)

This guide explains how to set up PetitMeow's **5 interactive remote bots** (QQ Official Bot v2, Telegram, Discord, KOOK, and WeChat ClawBot) and **14 notification channels** for safe remote start/stop, live fishing progress & daily summaries, custom action sequence triggers, hourly Star Order reminders, and radiant catch alerts.

> **Privacy & Security**: All remote listeners and push channels are **off by default** (zero silent networking). Secrets are encrypted via Android Keystore and excluded from cloud backups/device transfers. Every control command enforces constant-time sender verification and cross-task anti-crosstalk guards (R1–R5).

---

## 1. QQ Official Bot (API v2) Setup

### 1.1 QQ Open Platform Prerequisites

1. Sign in to [QQ Open Platform](https://q.qq.com/), open your bot app, and copy your **AppID** and **AppSecret**.
2. **Important Mobile Rule (Keep IP Allowlist Empty)**:
   - Leave **Server IP Allowlist** empty. Mobile devices switch IPs between Wi-Fi and cellular, which triggers `11298` / `40023002` errors if fixed IPs are set.
3. **Test Access & Proactive Messaging**:
   - Add your QQ account under **Internal Test Numbers**;
   - Open the bot profile card in mobile or desktop QQ and enable **Allow Proactive Messages**.
4. In PetitMeow, go to **Settings → Notifications & Remote Control → QQ Official Bot**:
   - Enter **AppID**;
   - Enter **AppSecret** and tap **Save Secret**;
   - Enable **DM Command Listener (WebSocket)** and wait until status shows Online.

### 1.2 Binding Your Owner OpenID

Except `/info` (`/信息`) for initial onboarding, every status, menu, remote start/stop, and fishing command enforces constant-time `MessageDigest.isEqual(ownerOpenId, senderOpenId)`:

1. DM `/info` (or `/信息`) to your bot to receive your personal `user_openid`.
2. Paste that `OpenID` into **Bound Receiver OpenID** in PetitMeow.
3. **Unbound Protection**: While empty, any DM receives a polite binding guide while leaking **zero** profile, task, or fishing data.
4. **Unauthorized Isolation**: Once bound, any other sender is politely refused with zero data leakage and zero side effects.

---

## 2. Remote Command Reference

All commands ignore leading/trailing spaces, letter case, and full-width spaces, supporting both English and Chinese aliases across QQ, Telegram, Discord, KOOK, and WeChat ClawBot:

### Core & Fishing Commands

| Command | Aliases | Access | Description |
| :--- | :--- | :--- | :--- |
| `/info` | `/信息` | Open (sender's own OpenID only) | Shows your OpenID, binding status, App version, and gateway state |
| `/menu` | `/help`, `/菜单`, `/帮助` | Bound Owner Only | Lists commands, profiles with `[Running]` / `[Idle]` badges, and 3-row quick buttons |
| `/status` | `/状态` | Bound Owner Only | Live queue progress bar, current task, virtual display/FPS health, latest run, and today's fishing |
| `/start [N]` | `/开始自动流 [N]`, `/开始任务 [N]`, `/开始 [N]` | Bound Owner Only | Starts the active profile (no arg) or `#N` (including custom sequences); blocks re-entry while running |
| `/stop` | `/停止自动流`, `/停止任务`, `/停止` | Bound Owner Only | Dispatches a safe stop signal with stage summary; replies cleanly when idle |
| `/fishing` | `/progress`, `/钓鱼进度` | Bound Owner Only | Shows active/latest session mode, elapsed time, casts/catches, rate/speed, rarity counts, rare species, and stop reason |
| `/summary` | `/钓鱼小结` | Bound Owner Only | Shows today's (`06:00` game day) sessions, duration, casts/catches/rate, grouped rare species, and estimated profit |

### Profile & Task Flow Commands

| Command | Aliases | Description |
| :--- | :--- | :--- |
| `/profiles` | `/flows`, `/方案` | List all profiles with active/running badge and enabled task counts |
| `/flow [N]` | `/tasks`, `/任务流` | Inspect tasks, enabled flags, and key options in active or `#N` profile |
| `/switch <N>` | `/select`, `/切换方案` | Switch the active profile (blocked while running) |
| `/enable <taskN> [flowN]` | `/启用任务` | Enable a task and persist (blocked while running) |
| `/disable <taskN> [flowN]` | `/禁用任务` | Disable a task and persist (blocked while running) |
| `/move <from> <to>` | `/移动任务` | Reorder a task in the flow (blocked while running) |
| `/run <taskN>` | `/单跑任务`, `/启动任务` | Run a single task from the active flow without mutating saved config |

---

## 3. QQ Inline Keyboard & 3-Tier Seamless Degradation

`/menu` attaches a 3-row QQ Bot API v2 command keyboard (`action.type = 2`, routed through the same constant-time auth and 10-minute `msg_id` deduplication):

- **Row 1**: Quick start for the first 3 profiles (`Start 1` | `Start 2` | `Start 3`; use `/start [N]` for others)
- **Row 2**: `■ Stop Current` | `Status` | `Menu`
- **Row 3**: `Fishing Progress` | `Fishing Summary`

If your QQ Bot account lacks custom keyboard or native Markdown permissions, the client increments `msg_seq` and degrades automatically without dropping messages:

1. **Tier 1**: `msg_type = 2` (Native Markdown) + `keyboard` (Inline Keyboard)
2. **Tier 2**: Strips `keyboard` and retries `msg_type = 2` (Markdown only)
3. **Tier 3**: Retries `msg_type = 0` (Structured Plain Text Card)

> Selecting **Plain Text Card** in Settings skips probing and sends `msg_type = 0` directly.

---

## 4. WeChat ClawBot & 14 Notification Channels

### 4.1 Interactive Remote Bot Platforms (5)

- **QQ Official Bot v2**: WebSocket listener + Native Markdown + 3-row Inline Keyboard + 3-tier fallback.
- **WeChat ClawBot (New in v0.3.11)**: WeChat push & session sync with hourly Star Order alerts, no-catch/radiant alerts, and run summaries.
- **Telegram Bot**: `getUpdates` long polling + `<blockquote expandable>` for long logs + `inline_keyboard` + `setMyCommands`.
- **Discord Bot / Webhook**: Gateway v10 + semantic-color Rich Embeds + progress bars + ActionRow buttons.
- **KOOK Bot**: WebSocket (`compress=0`) + `type=10` CardMessage with `action-group` buttons (fallback to `type=9` KMarkdown).

### 4.2 Push Channels & Alert Isolation (14 Channels Total)

Also supports **ServerChan (Turbo / 3), Gotify, DingTalk, WeCom, Feishu, Bark, SMTP Email (responsive HTML card + CID screenshot + plain-text fallback), Qmsg / QmsgV3, and Custom Webhooks**:

- **ServerChan / Gotify**: Compact GFM Markdown fishing tables (strictly zero raw HTML in ServerChan).
- **DingTalk**: Preserves unescaped `[MaaFwApp]` keyword prefix and `"  \n"` line breaks.
- **Bark**: JSON POST `/push` with `title`, `subtitle`, `body`, `group`, and `level`.
- **Alerts & Anti-Crosstalk (R1–R5)**: Supports run completion/failure, **hourly Star Order reminders**, **radiant/miracle catch alerts**, **no-catch alerts**, and thermal-pause alerts; R1–R5 cross-task isolation prevents stale status from leaking between consecutive runs.

---

## 5. Troubleshooting

- **`11298` / `40023002` (IP Allowlist)**: Clear the Server IP Allowlist in QQ Open Platform.
- **`4014` (Disallowed Intents)**: Verify C2C/group message event intents are enabled in QQ Open Platform.
- **`40054013` (Proactive Rejected)**: Enable Allow Proactive Messages on the bot profile card in QQ.
- **No Buttons Displayed**: Your bot account lacks custom keyboard permission; automatic degradation delivered Markdown/plain text, and text commands work identically.
