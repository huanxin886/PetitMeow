# Control Backends & Degradation Guide

[简体中文](../../zh/user/setup-backends.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

PetitMeow supports **three touch and screen-capture backends**, switchable at any time in **Settings → Execution Backend**:

1. **Shizuku (Wireless Debugging / ADB)** — **Recommended**, unlocks background virtual display and precise tension control
2. **Root** — Zero-pairing setup on rooted phones or cloud phones (includes Cloud Phone `uid=0` touch mode)
3. **Accessibility Service + MediaProjection** — Zero-elevation quick start (foreground only)

> **Quick pick**: Use **Shizuku** on standard Android 11+ phones (PC-free wireless debugging + background virtual display). Use **Root** on rooted devices or Android 10 cloud phones. Use **Accessibility + MediaProjection** if you want to try foreground automation right away without developer setup.

---

## 1. Capabilities & Auto-Degradation Matrix

| Item | Shizuku (Recommended) | Root | Accessibility + MediaProjection |
| :--- | :--- | :--- | :--- |
| Privilege level | `shell` (UID 2000) | `root` (hosted privileged service) | Regular app process |
| Foreground mode | Supported | Supported | Supported |
| Background virtual display (720P / 1080P) | Supported (Android 10+) | Supported (Android 10+) | **Not supported** (auto-falls back to foreground) |
| Lossless primary-screen migration / PiP | Supported | Supported | N/A (already foreground) |
| Touch channel | `MaaAndroidNativeController` | `MaaAndroidNativeController` (optional `uid=0` cloud-phone touch) | `MaaCustomController` + `dispatchGesture` |
| Fishing red-line pulse | Precise `45ms` hold / `115ms` release | Precise `45ms` hold / `115ms` release | **Auto-degraded to conservative `85ms` / `195ms`** |
| Concurrent multi-touch | Up to 5 contacts (`contact 0..4`) | Up to 5 contacts (`contact 0..4`) | Segmented single-touch steps (queue deduplication) |
| Fishing knock-audio UID isolation | Android 10+ non-exclusive `AudioPolicy` loopback-and-render (filtered by game UID) | Android 10+ non-exclusive `AudioPolicy` loopback-and-render (filtered by game UID) | `MediaProjection` + `AudioPlaybackCapture` (filtered by game UID) |
| Environment variable `PETIT_BACKEND_MODE` | `shizuku` | `root` | `accessibility` |

---

## 2. Common Prerequisites (Required for All Backends)

1. **Notification permission**: Required on Android 13+ for foreground keep-alive service, live progress, alerts, and emergency-stop notices.
2. **Battery optimization exemption**: Set PetitMeow to **Unrestricted** so Android does not kill it during unattended runs.
3. **Overlay permission (Foreground / Live Calibration)**: Allow **Display over other apps** for the floating control ball and calibration overlay.
4. **Virtual display & multi-server selector**: When using a virtual display, enable **「启动并进入星布谷地」 (`PetitStartApp`)** first so the game launches inside the virtual display. Switch packages globally via **`Game_ClientServer`**: **Official (`com.miHoYo.Planet`, default) / Bilibili (`com.miHoYo.Planet.bilibili`) / Global (`com.HoYoverse.Planet`) / Custom (`Game_CustomPackage`)**—automatically synced across launch/stop, island map, and blueprint tasks.

---

## 3. Per-Backend Setup Steps

### 3.1 Shizuku (Recommended, PC-Free on Android 11+)

1. Install and open [Shizuku](https://shizuku.rikka.app/).
2. On your phone, go to **Settings → About phone** and tap **Build number** repeatedly to enable **Developer options**.
3. Open **Developer options** and enable **Wireless debugging** (some OEM ROMs such as MIUI/HyperOS or ColorOS also require **USB debugging (Security settings)** or **Disable permission monitoring**).
4. Follow Shizuku's guide to complete **pairing-code pairing** and tap **Start**.
5. Open PetitMeow, choose **Shizuku** under **Settings → Execution Backend**, tap **Allow all the time**, and wait until it shows connected.

> On Android 9 / 10, or if wireless debugging stops after a reboot, restart Shizuku once using its `adb` command from a PC.

### 3.2 Root (Including Cloud Phones)

1. Ensure Magisk, KernelSU, APatch, or another Root manager is installed.
2. Open PetitMeow, switch to **Root** in Settings, and grant superuser permission.
3. **Cloud Phone `uid=0` Privileged Touch**: On Android 10 (API 29) cloud phones where screen capture works but touches do not register, enable **Root Privileged Touch (`uid=0`)** in Settings.

### 3.3 Accessibility Service + MediaProjection (Zero Elevation)

1. Switch to **Accessibility (Foreground Only)** in **Settings → Execution Backend**.
2. Go to system **Settings → Accessibility → Downloaded apps** and enable **PetitMeow Accessibility Service**.
   - **Android 13+ Restricted Settings**: If Android blocks a sideloaded APK, open **App info → top-right menu (⋮) → Allow restricted settings** first, then return to Accessibility.
3. When starting a task or taking a calibration capture, Android shows a **MediaProjection screen-capture prompt**:
   - **Android 14–16 note**: Always select **Entire screen** (do **not** select **A single app**), otherwise floating-ball switches or popups break capture. Android re-prompts after each service restart by design.
4. Switch back to *Petit Planet* in the foreground and start your task from the floating ball.

---

## 4. Background Virtual Display Features & Anti-15fps Tips

With Shizuku or Root enabled, you can run *Petit Planet* silently in a background virtual display while using your phone normally:

- **Direct Interactive Preview & Floating Keyboard**: Tap, drag, or fullscreen-zoom directly inside PetitMeow's live preview window. Open the edge-snapping **floating keyboard** whenever you need to type gift codes or chat messages.
- **One-Tap Lossless Primary Migration & PiP**: Tap **Migrate to Primary Screen** to bring the running game back to your main screen without restarting it. Returning to the home screen can also pop out a **Picture-in-Picture (PiP)** window to monitor progress.
- **Pure-Black OLED Anti-Touch Screensaver**: Toggle the pure-black screensaver during long runs to save OLED power and prevent pocket taps.
- **Anti-15fps Focus Boost**: Some ColorOS / HyperOS ROMs throttle background virtual displays to 15 FPS. Enable **Virtual Display Focus Boost** in Settings to keep recognition smooth at 30 FPS.
- **Hardware Screen-Off Keep-Alive**: Supports locking the screen during background virtual-display runs while keeping thermal guards active.

---

## 5. Accessibility Auto-Degradation Details

Because `AccessibilityService.dispatchGesture()` carries IPC scheduling latency and cannot sustain 45ms short pulses, `PETIT_BACKEND_MODE=accessibility` automatically applies these safeguards:

- **Foreground-only enforcement**: Attempting to launch a virtual display shows a notice and falls back to foreground mode.
- **Conservative red-line pulse**: Relaxes fishing tension pulses from `45ms / 115ms` to `85ms / 195ms`, keeping fingers lifted during frame capture so gesture queues never pile up.
- **Single-finger patrol degradation**: Multi-touch patrol tasks (coastal/river/pond/bridge fishing, coastal pickup, beacon nav) degrade cleanly to segmented single-finger steps and stop-to-turn camera drags.
- **Stroke continuation & cleanup**: Long-press reeling uses API 26+ `StrokeDescription(..., willContinue=true)`. Stopping, erroring, or emergency-stopping cancels active strokes immediately.
- **Minimap & map-zoom degradation**: Hides the virtual-display floating minimap on `Display #0`, and prompts you to manually pinch-zoom out during `PetitIslandMapInit` / `PetitIslandMapUpdate`.

> Switch to **Shizuku** for tighter red-line control on rare fish or unattended background runs.

---

## 6. Emergency Stop & Touch Safety

- **Hardware-key emergency stop**:
  - Press **Volume Down** while a task is running for a quick stop;
  - With the Accessibility service enabled, pressing **Volume Up + Volume Down together within `300ms`** from any screen immediately calls `stop()`, releases all contacts, and shows a confirmation notice.
- **RAII `TouchGuard` release**: Every press, swipe, and hold in the Native Agent is owned by `TouchGuard`, guaranteeing clean finger release on normal exit, errors, timeouts, or emergency stop.
