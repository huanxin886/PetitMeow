# PetitMeow Local MCP Server & BYOK AI Guide

[简体中文](../../zh/user/mcp-guide.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Backend Setup](setup-backends.md) · [Live Calibration](calibration-guide.md) · [Remote Control & Notifications](qqbot-guide.md) · [Changelog](../../../CHANGELOG.en.md)

PetitMeow embeds a local, zero-third-party-HTTP-dependency **Model Context Protocol (MCP) Streamable HTTP server** (`com.aliothmoon.maafw.mcp`). Desktop or local coding agents (Claude Code, Codex CLI, Cursor, Windsurf, or custom MCP clients) can connect over `adb forward` to inspect logs, edit task queues, calibrate templates, plan planet blueprints, and drive the isolated `1280×720` background virtual display.

> [!NOTE]
> **Decoupled MCP Bridge vs Built-In BYOK AI Assistant**:
> - The external **MCP Server (`mcp/`)** and the in-app **BYOK AI Assistant (`ai/`)** share the internal `capability/` registry while remaining independent of each other.
> - **MCP Server**: Off by default, makes zero outbound requests, bundles zero LLM SDKs, and stores its 256-bit Bearer token in `petit_mcp_settings.xml` (excluded from portable config exports, cloud backups, and device transfers).
> - **BYOK AI Assistant**: Off by default under **Settings -> AI Assistant**. Connects directly to your own OpenAI-compatible endpoint with your own AndroidKeyStore-encrypted API key, pauses any non-read-only tool call (`CONFIG_WRITE` / `VIRTUAL_DISPLAY_CONTROL`) for explicit human approval, masks bottom-right UIDs on screenshots, scrubs logs, and hard-blocks CAPTCHA, payment, top-up, and account-logout actions.

---

## 1. Quick Connection Setup

PetitMeow ships a pure Python 3 standard-library stdio proxy at [`scripts/mcp/petitmeow_mcp_proxy.py`](../../../scripts/mcp/petitmeow_mcp_proxy.py) (requires zero `pip` packages). The proxy ignores system HTTP proxies, blocks HTTP 3xx redirects, strips `Origin` headers, and redacts token values from `stderr`.

### Method A: `adb forward` Loopback Tunnel (Recommended)

Keep **LAN Binding** turned **Off** on your phone so the phone listens strictly on `127.0.0.1:18421` and never exposes a socket on Wi-Fi.

1. On your phone, open **Settings -> MCP Server**, turn on the master toggle, and tap **Copy Token** (64 lowercase hex characters).
2. Export the token as `PETITMEOW_MCP_TOKEN` in your desktop environment or MCP client config.
3. Add this server block to your MCP client (`~/.claude.json`, `.cursor/mcp.json`, or Codex config; you can also copy this template directly from the phone UI):

```json
{
  "mcpServers": {
    "petitmeow-mobile": {
      "command": "python",
      "args": [
        "scripts/mcp/petitmeow_mcp_proxy.py",
        "--adb-forward",
        "--local-port",
        "18421",
        "--remote-port",
        "18421",
        "--token-env",
        "PETITMEOW_MCP_TOKEN"
      ],
      "env": {
        "PETITMEOW_MCP_TOKEN": "<PASTE_64_LOWERCASE_HEX_TOKEN>"
      }
    }
  }
}
```

- **Multiple ADB devices connected**: Append `"--serial", "<device_serial>"` to `args`.
- **Custom `adb` binary location**: Append `"--adb-path", "<path_to_adb>"` to `args`.

### Method B: Trusted Private LAN Connection (Explicit Opt-In)

> [!WARNING]
> LAN mode binds `0.0.0.0:<port>` over plaintext HTTP. Enable it only temporarily on a private home LAN, never on public, campus, hotel, or shared Wi-Fi. Turn off **LAN Binding** and tap **Rotate Token** when you finish.

1. Open **Settings -> MCP Server**, turn on **LAN Binding**, and confirm the risk prompt.
2. Note the device IPv4 address shown on the status badge (for example `192.168.1.42`).
3. Point the stdio proxy at `--url`:

```json
{
  "mcpServers": {
    "petitmeow-mobile": {
      "command": "python",
      "args": [
        "scripts/mcp/petitmeow_mcp_proxy.py",
        "--url",
        "http://192.168.1.42:18421/mcp",
        "--token-env",
        "PETITMEOW_MCP_TOKEN"
      ],
      "env": {
        "PETITMEOW_MCP_TOKEN": "<PASTE_64_LOWERCASE_HEX_TOKEN>"
      }
    }
  }
}
```

### Proxy Self-Test & Bundled Agent Skill

- Run the offline proxy unit suite from the repository root:

```bash
python -m unittest scripts/mcp/test_petitmeow_mcp_proxy.py
```

- Pair your coding agent with [`ai/skills/petitmeow-setup/SKILL.md`](../../../ai/skills/petitmeow-setup/SKILL.md) so the agent follows inspect-first diagnostics, atomic batch writes, and UID-masking discipline automatically.

---

## 2. Capability Reference (68 Tools + 6 Read-Only Resources)

All 68 tools are partitioned across three live-switchable permission tiers. Turning on the MCP server enables only `READ_ONLY` by default; `CONFIG_WRITE` and `VIRTUAL_DISPLAY_CONTROL` remain disabled until you toggle them on in **Settings -> MCP Server** (tier changes take effect immediately without restarting the socket).

### 2.1 `READ_ONLY` Tier (20 Tools, Enabled by Default)

| # | Tool Name | Key Arguments & Returned Data |
| ---: | :--- | :--- |
| 1 | `get_setup_status` | App version, runner phase, active backend, enabled MCP tiers, virtual display readiness, profile list, and prerequisite checks. |
| 2 | `list_tasks` | Lists public user-facing tasks (hides `developer` experimental tasks except `PetitInspectUI`) with labels, groups, descriptions, and option keys. |
| 3 | `get_task_options` | Accepts `task_name` (and optional `page_id`) to return option schemas, allowed cases/inputs, defaults, and active configured values. |
| 4 | `read_manual` | Lists available manual sections when `section` is omitted, or returns the requested setup, backend, or calibration section. |
| 5 | `list_config_backups` | Lists automatic configuration backups newest-first (retains up to 20 snapshots). |
| 6 | `read_recent_logs` | Filters, deduplicates, and scrubs recent runtime, error, and OCR log lines through `TelemetryScrubber`. |
| 7 | `list_error_snapshots` | Lists recent diagnostic images under `on_error/` and `mcp_captures/` newest-first with scrubbed metadata. |
| 8 | `verify_runtime_health` | Checks `libpetit_agent.so`, MaaFramework `.so` libraries, template counts, ONNX SHA-256 digests, registered C++ actions (`60`), and default-off telemetry state. |
| 9 | `get_task_status` | Non-blocking poll of active runner phase, current task/step, elapsed milliseconds, recent run history (up to 20), and scrubbed progress lines. |
| 10 | `get_session_overrides` | Returns active in-memory transient `pipeline_override` entries (capped at 64 entries). |
| 11 | `get_device_and_backend_info` | Device model, Android API level, physical screen size, safe-area insets, active control backend, battery percentage/charging state, and FGS status. |
| 12 | `get_anchor_overrides` | Returns `1280×720` baseline defaults, saved `overrides/` profiles, and effective mapped device pixels across all 18 points + 33 ROIs. |
| 13 | `list_cached_islands` | Lists cached island panoramas under `<piRoot>/cache/islands/` with display name, tree/object counts, override `revision`, zone counts, and timestamp. |
| 14 | `get_island_map_summary` | Returns species counts, active vs excluded trees under `include_zones`/`exclude_zones`, daily progress, calibration constants, and live pose for `island_id` (redacts `self_player_name` into boolean `has_self_player_name`). |
| 15 | `export_diagnostic_bundle` | Exports the S0.5 6-file redacted diagnostic ZIP (`manifest.json`, `summary.txt`, `events.jsonl`, `progress.json`, `display.json`, `config.redacted.json`) even before any task has run (`executionId == null`). |
| 16 | `inspect_resources` | Audits installed PI assets against `manifest.json`: reports `bundled`/`custom` source, missing or modified files, stale temp files, and model variant state. |
| 17 | `blueprint_list_packs` | Lists stored planet blueprint packs under `<piRoot>/overrides/blueprints/` with `USER_UPLOAD`/`AI_MCP` source, `island_type`, cell/KEEP counts, SHA-256, and active flag. |
| 18 | `blueprint_inspect_pack` | Inspects the active or specified `pack_id`: `world-cell-v1` coordinate contract, bounding scope, `KEEP` protected zones, topological validity, and paginated targets. |
| 19 | `blueprint_diff_and_plan` | Runs zero-touch 3-way diffing and topological batch planning: returns exact 8-state progress counters (`UNKNOWN` preserved in denominator), conflicts, `KEEP` audit, planned batches, and B1/B3 calibration gate status. |
| 20 | `blueprint_list_materials` | Lists all **29 road paving materials** and **15 white-line stamp patterns** with match RGB, daylight preview RGB, color group, and `tileArt` CSV code (filterable by `color_group` or query). |

### 2.2 `CONFIG_WRITE` Tier (24 Tools, Off by Default)

Every mutating configuration tool validates inputs strictly and creates an automatic pre-write backup before touching disk.

| # | Tool Name | Key Arguments & Mutation Behavior |
| ---: | :--- | :--- |
| 21 | `set_task_enabled` | Toggles `enabled` on a task instance inside a profile page (auto-backup). |
| 22 | `add_task` | Inserts a public task into a profile page at an optional `index` with optional initial `options`. |
| 23 | `remove_task` | Removes a task instance from a profile page (auto-backup). |
| 24 | `reorder_tasks` | Reorders a profile's queue given the complete permutation of task names or `instanceId`s (rejects missing, duplicate, or unknown entries). |
| 25 | `set_task_option` | Validates and writes a single task option (`select`, `switch`, or `inputs`) on a profile page. |
| 26 | `set_page_loop` | Updates queue loop parameters (`enabled`, `count`, `interval_secs`, `stop_on_error`). |
| 27 | `apply_task_config_batch` | Transactional batch of `1..50` task mutations: validates against a deep copy first; writes zero changes on any error and creates a single backup on commit. |
| 28 | `restore_config_backup` | Validates `backup_name` against a strict filename regex, backs up current state first, and swaps atomically. |
| 29 | `manage_session_overrides` | `get`, `set`, `delete`, or `clear` transient in-memory `pipeline_override` entries (max 64). |
| 30 | `reload_runtime` | While runner is idle, validates `interface.json`, reloads `ProjectRepository` resources/overrides, and flushes `OfflineOcrEngine` sessions. |
| 31 | `set_anchor_override` | Validates `Anchor` enum and `1280×720` bounds, backs up the existing profile, and atomically writes `overrides/profiles/<w>x<h>.json`. |
| 32 | `reset_anchor_overrides` | Backs up the current profile and resets listed slot keys, a category module, or all overrides to `default_anchors.json`. |
| 33 | `manage_redeem_codes` | `list`, `add`, `remove`, or `clear` custom `PetitRedeemCodes` entries (deduplicated against built-in codes; output masked as `prefix****`). |
| 34 | `set_map_overrides` | Atomically updates `user_overrides.json` for a cached `island_id` (`include_zones`, `exclude_zones`, `excluded_ids`, `force_included_ids`, `reset_false_positives`, `clear_zones`), saves `user_overrides.backup.json`, and increments `revision++` for zero-restart agent hot-reload. |
| 35 | `manage_resources` | Maintains installed PI assets while idle without ever deleting `overrides/`: `sync_bundled` restores clean bundled files and prunes obsolete files; `merge_missing` fills only missing files. |
| 36 | `blueprint_upsert_pack` | Creates or updates an `AI_MCP` blueprint pack from full `blueprint_json` or declarative directives (`island_type`, `name`, `keep_rects`, `rects`, `lines`, `cells`), compiling to `world-cell-v1` with `defaultPolicy = KEEP`. |
| 37 | `blueprint_import_pack_json` | Validates and imports a standalone shareable `world-cell-v1` JSON (rejects cycles, `KEEP` overlaps, or leaked local account/journal fields). |
| 38 | `blueprint_set_active_pack` | Sets `active_pack_id` used by `PetitPlanetBlueprintBuild`. |
| 39 | `blueprint_delete_pack` | Deletes a stored blueprint pack and clears `active_pack_id` safely if it was active. |
| 40 | `blueprint_replace_material` | Replaces a single paving material (`from_material -> to_material`), an entire `color_group`, or auto-maps unsupported tiles to the closest unlocked tiles via CIELAB ΔE2000 / `tileArt` RGB while respecting `KEEP` zones and repacking `3×3` brushes. |
| 41 | `blueprint_import_road_plan` | Compiles a PC `island-roads-v1` JSON or `tileArt` CSV road layout into `world-cell-v1` at `(anchor_gx, anchor_gz)` using optimal `3×3` brush packing. |
| 42 | `blueprint_set_position` | Atomically shifts a blueprint pack's targets, scope, and `protectedZones` to `(anchor_gx, anchor_gz)` using `top_left` or `center` alignment. |
| 43 | `blueprint_auto_plan_site` | Scans cached island BPP terrain, elevation, and walkability grids to rank flat open build sites by quadrant with foundation-leveling reports (optionally moves the pack to site `#1`). |
| 44 | `blueprint_extract_region` | Extracts a 1:1 multi-layer planet blueprint (elevation, water, road material, oriented white-line stamps) from live UBLK cache or cached BPP terrain within `[source_min_gx..source_max_gx, source_min_gz..source_max_gz]`. |

### 2.3 `VIRTUAL_DISPLAY_CONTROL` Tier (24 Tools, Off by Default)

> [!IMPORTANT]
> **Display Isolation & UID Masking**:
> Touch and key injection tools target `MaaFwVirtualDisplay` (`displayId > 0`) by default and **forbid unattended touch injection on primary `Display #0`**. Captures default to `mask_uid = true`, blacking out the bottom-right UID watermark before returning file paths or inline base64 blocks. On the Accessibility backend, `game_multi_touch` returns `unsupported_backend` by design.
>
> **Native `--probe` Operations (8 Ops)**: Offline C++ vision probes dispatch through `libpetit_agent.so --probe` (and host `petit_probe`), supporting `inspect_water_vision`, `inspect_coastal_ai` (benchmarks all 8 dual-precision ONNX model pairs), `match_template_region`, `sample_region_colors`, `detect_incoming_call`, `detect_game_state`, `test_template`, and `nav_detect` (`objects | arrow | dhash | all`).

| # | Tool Name | Key Arguments & Execution Safeguards |
| ---: | :--- | :--- |
| 45 | `get_virtual_display_status` | Returns active `MaaFwVirtualDisplay` `displayId`, resolution, DPI, flag tier, target package installation/focus state, and visible packages. |
| 46 | `capture_game_screen` | Captures to `mcp_captures/` (`mask_uid = true` default) with optional `40px`/`80px` coordinate grid, `png`/`jpeg` encoding, and `inline_base64` output. |
| 47 | `move_camera` | Rotates or pitches camera from safe origin `(660, 290)` by `dx`/`dy` or yaw `degrees` (`~5.0 px/deg`), splitting long drags into clamped `|dx|<=220, |dy|<=130` segments. |
| 48 | `game_click` | Taps or holds normalized `1280×720` `(x, y)` for `0.02..2.5s` with `try/finally` finger release. |
| 49 | `run_task_entry` | Runs one public task synchronously (`5..300s` timeout cap) and returns scrubbed execution logs. |
| 50 | `start_task` | Starts one public task asynchronously (`10..28800s` timeout, default `1800s`). |
| 51 | `start_task_queue` | Runs a sequential queue of `1..20` public tasks asynchronously with optional `stop_on_error`, `loop_config`, and `start_from_index`. |
| 52 | `stop_task` | Signals graceful stop on the active task or queue and waits until runner reaches idle. |
| 53 | `restart_task` | Stops any active run, optionally runs `reload_runtime`, and relaunches the requested task/queue or active profile. |
| 54 | `manage_virtual_display` | Creates, recreates, or destroys `MaaFwVirtualDisplay`, or launches, focuses, or force-stops an allowlisted game package inside it. |
| 55 | `game_joystick_move` | Holds virtual joystick at `(266, 523)` along `angle_deg`, 8-way `direction` (`N..NW`), or `dx`/`dy`, with optional `auto_jump` at `(992, 411)`. |
| 56 | `game_swipe` | Executes an interpolated single-finger swipe in `1280×720` coordinates with optional `hold_before_s` / `hold_after_s` and `try/finally` release. |
| 57 | `game_hold_and_capture` | Holds `(x, y)` (with optional drag to `(move_to_x, move_to_y)`), grabs a frame mid-hold (for bobber aim or charge states), and releases cleanly. |
| 58 | `game_multi_touch` | Two-finger pinch gesture on contacts `0` and `1` (`duration_ms <= 2000`; requires Shizuku or Root). |
| 59 | `game_input_text` | Types text into the focused virtual-display window without echoing plaintext into logs, optionally tapping `(1215, 668)` to dismiss the Unity input bar. |
| 60 | `inspect_water_vision` | Runs `--probe inspect_water_vision` for coastal/river water masks, fish shadow boxes, and shoreline collectibles. |
| 61 | `ocr_game_region` | Runs offline PP-OCRv6 on a live or saved ROI, automatically stripping bottom-right UID regions and scrubbing text. |
| 62 | `sample_region_colors` | Computes ROI BGR/HSV summaries, channel ratios, cream-bubble ratio, and charcoal interact-capsule ratio. |
| 63 | `match_template_region` | Multi-scale template matching (`CCoeffNormed` + `1 - SqDiffNormed`) via `--probe`. |
| 64 | `detect_game_state` | Single-frame detector summary: dialogue bubble/choices, modal dialog, interact capsules, jump/sprint prompts, yellow hook, tongs/bug icons, bobber, stamina `0`, beacon, incoming call, and water presence. |
| 65 | `capture_burst_frames` | Captures `2..20` consecutive frames (`mask_uid = true` default) with optional transient trigger (`yellow_blob`, `brown_pill`, or `frame_diff`). |
| 66 | `crop_and_test_template` | Crops a template (`rgb`, `l`, or `rgba_waterdrop`), scores it across positive/negative frames via `--probe test_template`, and optionally saves to `overrides/images/<rel>` with backup. |
| 67 | `wait_for_ui_state` | Polls server-side (`1..30s`) until an `ocr`, `template`, `game_state`, or frame-stability condition holds. |
| 68 | `blueprint_dispatch_build` | Validates conflicts, `KEEP` zones, and B1/B3 calibration gates before dispatching `PetitPlanetBlueprintBuild` (defaults to zero-touch `dry_run`; live `verified_batch` placement fails closed with `calibration_gate_blocked` / `zero_touch_guaranteed` until calibration gates pass). |

### 2.4 Read-Only MCP Resources (6 Total)

| Resource URI | MIME Type | Returned Payload |
| :--- | :--- | :--- |
| `petitmeow://status` | `application/json` | Live snapshot matching `get_setup_status`. |
| `petitmeow://tasks` | `application/json` | Public task catalog matching `list_tasks`. |
| `petitmeow://anchors` | `application/json` | All 51 calibration slots (18 points + 33 ROIs) matching `get_anchor_overrides`. |
| `petitmeow://templates` | `application/json` | Bundled `resource/image/` and custom `overrides/images/` template inventory with override flags. |
| `petitmeow://manual` | `text/markdown` | Combined setup, backend, and calibration reference markdown. |
| `petitmeow://blueprints/active` | `application/json` | Active planet blueprint pack metadata, `world-cell-v1` contract, `KEEP` zones, and stored pack list. |

---

## 3. Common Multi-Tool Agent Workflows

1. **Zero-Touch Failure Triage (`READ_ONLY` only)**:
   Call `get_setup_status` -> `verify_runtime_health` -> `read_recent_logs` -> `export_diagnostic_bundle`. You get the full 6-file redacted audit summary without touching user configs or game input.
2. **Remote Template & ROI Calibration (`CONFIG_WRITE` + `VIRTUAL_DISPLAY_CONTROL`)**:
   Call `capture_game_screen(draw_grid=true)` -> `crop_and_test_template` against positive and negative frames -> `set_anchor_override` -> `reload_runtime`. Custom assets land in `<piRoot>/overrides/` and survive APK updates.
3. **Safe Planet Blueprint Planning (`READ_ONLY` + `CONFIG_WRITE`)**:
   Call `list_cached_islands` -> `blueprint_list_materials` -> `blueprint_upsert_pack` (or `blueprint_import_road_plan`) -> `blueprint_auto_plan_site` -> `blueprint_diff_and_plan` to verify zero `KEEP`-zone collisions and inspect the 8-state batch preview before running any `dry_run`.

---

## 4. HTTP Protocol, Security Gate & Keep-Alive

### Endpoints

- Protocol revision: `2025-03-26` (MCP Streamable HTTP / JSON-RPC 2.0), server name `petitmeow-mobile-mcp`.
- `POST /mcp`: Handles `initialize`, `ping`, `notifications/initialized` (`202 Accepted`), `tools/list`, `tools/call` (text + inline base64 image blocks + `isError`), `resources/list`, and `resources/read`.
- `GET /mcp/v1/health`: Authenticated health probe returning `{"ok":true,"version":"...","port":...,"bind_host":"...","lan_opt_in":...,"tiers":[...]}`.
- `GET /mcp/v1/tools`: Authenticated list of tool names active under the currently enabled permission tiers.

### 6-Step Request Security Gate

Every incoming HTTP request passes six checks in order:

1. **`Origin` Header Rejection**: Any request carrying an `Origin` header (case-insensitive) immediately receives `403 Forbidden`, blocking browser CSRF and DNS-rebinding attacks.
2. **`Host` Allowlist**: Accepts only `127.0.0.1:<port>`, `localhost:<port>`, and `[::1]:<port>` when LAN Binding is off; adds enumerated local non-loopback IPv4 `<lan_ip>:<port>` entries only while `lanOptIn = true`. Everything else receives `403 Forbidden`.
3. **Constant-Time 256-Bit Bearer Check**: Requires `Authorization: Bearer <64_lowercase_hex>`, verified in constant time via `MessageDigest.isEqual`. Failures return `401 Unauthorized` with `WWW-Authenticate: Bearer` and never echo the token.
4. **Anti-Smuggling & Payload Bounds**: Rejects dual `Transfer-Encoding` + `Content-Length` headers, caps headers at `16 KiB` (`431`), caps request bodies at `2 MiB` (`413`), sets socket `SO_TIMEOUT = 15s`, and returns `503` when the bounded worker queue is full.
5. **No-Store Hardened Headers**: Every response sets `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, and `Connection: close`. Neither server nor proxy follows HTTP 3xx redirects.
6. **Credential Hygiene & Backup Exclusion**:
   - The UI masks tokens (`abcd...wxyz`), tags copied tokens with `ClipDescription.EXTRA_IS_SENSITIVE` on Android 13+, and supports zero-downtime **Rotate Token** (old tokens immediately fail with `401`).
   - Release builds exclude `petit_mcp_settings.xml` from both legacy backup ([`app/src/main/res/xml/backup_rules.xml`](../../../app/src/main/res/xml/backup_rules.xml)) and API 31+ cloud backup / device transfer ([`app/src/main/res/xml/data_extraction_rules.xml`](../../../app/src/main/res/xml/data_extraction_rules.xml)).
   - If you zip `Android/data/io.github.huanxin886.petitmeow/files/` manually, exclude `mcp_captures/` and `ai-backups/` first.

### Foreground Keep-Alive & Port Conflicts

- While enabled, MCP runs an independent foreground service `McpControlBridgeService` (`foregroundServiceType="specialUse"`) with a **Stop MCP** notification action so the socket stays reachable between task runs.
- If Android 14+ background-launch policy denies starting the foreground service, MCP degrades cleanly to listening while the app process remains alive and displays a status badge in **Settings -> MCP Server**.
- If port `18421` conflicts with another tool, pick any free port in `1024..65535` under **Settings -> MCP Server** and update `--local-port` / `--remote-port` (or `--url`) in your MCP client config to match.
