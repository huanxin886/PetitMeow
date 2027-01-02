# Control Backends & Virtual Display Setup Guide

[简体中文](../../zh/user/setup-backends.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Live Calibration](calibration-guide.md) · [Remote Control & Notifications](qqbot-guide.md) · [Local MCP Guide](mcp-guide.md) · [Changelog](../../../CHANGELOG.en.md)

PetitMeow supports three screen-capture and touch backends on Android. Switch between them at any time under **Settings -> Execution Backend**:

1. **Shizuku (Wireless Debugging / ADB)**: Recommended for unrooted Android 10+ devices. Runs the game in a silent `1280×720` background virtual display while you use other apps or turn off the screen.
2. **Root (Magisk / KernelSU / APatch)**: Recommended for rooted phones, emulators, and cloud phones. Needs no wireless pairing, persists across reboots, and includes a dedicated `uid=0` touch mode for Android 10 cloud phones.
3. **Accessibility Service + MediaProjection**: Zero-privilege option for Android 9+ devices when you want to test foreground automation without enabling Developer Options or Root.

> [!TIP]
> **30-Second Backend Picker**:
> - **Unrooted phone on Android 11+**: Pick **Shizuku** (100% on-device wireless pairing, no PC required).
> - **Unrooted phone on Android 10**: Pick **Shizuku** (supports background virtual display after a one-time PC `adb` bootstrap per reboot).
> - **Rooted phone, PC emulator, or cloud phone**: Pick **Root** (enable **Root Privileged Touch (`uid=0`)** if an Android 10 cloud phone ignores taps).
> - **Android 9 phone or quick foreground trial**: Pick **Accessibility + MediaProjection**.

---

## 1. Backend Capabilities & Auto-Degradation Matrix

| Capability | Shizuku (Recommended) | Root | Accessibility + MediaProjection |
| :--- | :--- | :--- | :--- |
| Privilege identity | `shell` (UID 2000) | `root` (hosted privileged service) | Standard app process |
| Minimum Android version | Android 9+ (virtual display requires Android 10+) | Android 9+ (virtual display requires Android 10+) | Android 9+ (API 28+) |
| Background virtual display (`1280×720` baseline) | Yes (Android 10+) | Yes (Android 10+) | No (runs on foreground physical screen only) |
| Lossless primary-screen migration & PiP | Yes | Yes | Not applicable (already on primary screen) |
| Touch controller | `MaaAndroidNativeController` | `MaaAndroidNativeController` (optional `uid=0` touch) | `MaaCustomController` (`dispatchGesture`) |
| Concurrent multi-touch | Up to 5 contacts (`contact 0..4`) | Up to 5 contacts (`contact 0..4`) | Degrades to segmented single-touch (`260ms` steps) |
| Fishing red-line tension pulse | `45ms` hold / `115ms` release | `45ms` hold / `115ms` release | Auto-relaxes to `85ms` hold / `195ms` release |
| Island map pinch-zoom (`PetitIslandMapInit`) | Automatic two-finger pinch | Automatic two-finger pinch | Prompts for manual pinch-zoom (`8s` grace window) |
| `Display #0` FloatingX minimap overlay | Supported when virtual display `id > 0` | Supported when virtual display `id > 0` | Auto-hidden to prevent screen-capture self-occlusion |
| World-map terrain cache (UBLK / BPP) discovery | Automatic (multi-user & volume aware) | Automatic (multi-user & volume aware) | Pure-vision fallback unless cache is readable |
| Knock-audio bite isolation (music-safe) | Android 10+ non-exclusive `AudioPolicy` by game UID | Android 10+ non-exclusive `AudioPolicy` by game UID | `MediaProjection` + `AudioPlaybackCapture` by game UID |
| Runtime `PETIT_BACKEND_MODE` | `shizuku` | `root` | `accessibility` |

---

## 2. Resolution Baseline (`1280×720` vs `hd_1080p`) & In-Game Settings

Before running any backend, verify two display rules so templates, OCR boxes, and touch points line up on the first try:

- **Standard `1280×720` (720P) Baseline**: The background virtual display and all full-automation vision pipelines target **`1280×720` at `240 DPI`** (native 16:9). Keep background mode enabled at its default `1280×720` preset for unattended dailies, fishing, beachcombing, woodcutting, cooking, and scanning.
- **Scope of the `hd_1080p` (`1920×1080`) Layer**: The bundled `resource_1080p` (`hd_1080p`) asset layer applies only to designated foreground and high-DPI adaptation scenarios (such as foreground companion exploration assist and specific HD template checks). Do not force custom virtual-display resolutions or switch full-automation queues onto non-16:9 native resolutions unless foreground mode is required.
- **In-Game Display Baseline**: Open the in-game **Phone -> Settings -> Display** menu, set **UI Indent (`UI缩进`) to `0`**, lock frame rate to **30 FPS**, and turn off heavy color-shift eye-care filters.
- **Disable HarmonyOS / EMUI "Smart Resolution"**: On Huawei and Honor devices, system **Smart resolution** dynamically rescales off-screen surfaces and breaks template matching in background mode. Open system **Settings -> Display & brightness -> Screen resolution** and turn off **Smart resolution** before starting.

---

## 3. Common Prerequisites for All Backends

1. **Notifications (Android 13+)**: Allow notifications so Android keeps the foreground runner service alive and shows live task progress, thermal warnings, and stop actions.
2. **Unrestricted Battery Usage**: Set PetitMeow (and Shizuku, if used) to **Unrestricted** / **No restrictions** so the OS does not suspend the C++20 native agent when the screen turns off.
3. **Display Over Other Apps**: Required for the foreground floating control ball, Live Calibration canvas, and the `Display #0` FloatingX minimap overlay.
4. **Target Server & `PetitStartApp`**: Select your game client globally under **`Game_ClientServer`**:
   - **Official CN** (`com.miHoYo.Planet`, default)
   - **Bilibili** (`com.miHoYo.Planet.bilibili`)
   - **Global** (`com.HoYoverse.Planet`)
   - **Custom** (`Game_CustomPackage`)
   When using a background virtual display, enable **`PetitStartApp`** at the start of your queue so PetitMeow launches *Petit Planet* directly inside the virtual display instead of letting it open on your physical screen.

---

## 4. Step-by-Step Backend Configuration

### 4.1 Shizuku on Android 11+ (PC-Free Wireless Debugging)

1. Install [Shizuku](https://shizuku.rikka.app/) on your phone.
2. Open system **Settings -> About phone** and tap **Build number** (or OS version on MIUI/HyperOS/ColorOS) 7 times until **Developer options** is enabled.
3. Open **Developer options** and turn on **Wireless debugging**:
   - **Xiaomi / Redmi / POCO (MIUI & HyperOS)**: Scroll down inside Developer options and also turn on **USB debugging (Security settings)** (requires an active SIM card and Mi Account sign-in). Without this toggle, Shizuku starts normally, yet Android silently drops every simulated touch.
   - **OPPO / OnePlus / Realme (ColorOS)**: Scroll to the bottom of Developer options and turn on **Disable permission monitoring**.
   - Turn on **Disable adb authorization timeout** if your ROM provides it.
4. Connected to Wi-Fi, tap **Wireless debugging -> Pair device with pairing code**. Pull down the Shizuku notification, enter the 6-digit pairing code, then return to Shizuku and tap **Start**.
5. In PetitMeow, open **Settings -> Execution Backend**, choose **Shizuku**, tap **Allow all the time**, and confirm the status indicator reads **Connected**.

> [!NOTE]
> Once Shizuku is running on Android 11+, you can turn off Wi-Fi or switch to mobile data during normal play. You only need Wi-Fi again if the phone reboots or the system kills the `shizuku_server` daemon.

### 4.2 Shizuku on Android 10 (One-Time PC ADB Bootstrap)

Android 10 (API 29) supports PetitMeow's `1280×720` background virtual display, though it lacks Android 11's on-device wireless pairing UI. You must start Shizuku once from a computer after each phone reboot:

1. Enable **Developer options -> USB debugging** on the phone (plus **USB debugging (Security settings)** on Xiaomi devices).
2. Connect the phone to a PC with Android `platform-tools` (`adb`) installed, verify `adb devices` shows `device`, and run:

```bash
adb shell sh /sdcard/Android/data/moe.shizuku.privileged.api/start.sh
```

3. Unplug the USB cable, authorize **Shizuku** in PetitMeow under **Settings -> Execution Backend**, and run background virtual-display tasks normally. Re-run the `adb shell` command only after rebooting the phone.

### 4.3 Root (Magisk / KernelSU / APatch & Cloud Phones)

1. Verify root access works in your root manager:
   - **KernelSU / APatch users**: Open the manager app first and explicitly grant superuser permission to `io.github.huanxin886.petitmeow` (root detection fails closed if the package is not allowlisted in KernelSU).
2. In PetitMeow, open **Settings -> Execution Backend**, choose **Root**, and grant permanent superuser access when prompted.
3. **Android 10 Cloud Phone `uid=0` Touch Fix**: Some Android 10 (API 29) cloud-phone ROMs render video inside the virtual display normally while rejecting `shell`-level input injection. Turn on **Root Privileged Touch (`uid=0`)** in Settings so touch events are dispatched with root UID privileges.

### 4.4 Accessibility Service + MediaProjection (Zero-Privilege Foreground)

1. In PetitMeow, open **Settings -> Execution Backend** and select **Accessibility (Foreground Only)**.
2. Open system **Settings -> Accessibility -> Downloaded apps** and enable **PetitMeow Accessibility Service**:
   - **Android 13+ "Restricted settings" block**: If Android greys out the toggle for a sideloaded APK, open system **Settings -> Apps -> PetitMeow -> top-right menu (⋮) -> Allow restricted settings**, authenticate with your lock screen, and return to Accessibility to turn the service on.
3. Tap **Start** on a task (or capture a frame in Calibration Mode) to trigger the Android **MediaProjection** screen-capture dialog:
   - **Android 14–16 mandatory choice**: Always select **Entire screen** (do **not** choose **A single app**). Single-app capture freezes or goes black whenever the floating control ball expands, a dialog opens, or activities switch. Android requires re-confirming this dialog each time the capture service restarts.
4. Keep *Petit Planet* visible in the foreground on an idle overworld screen and start or stop tasks from the floating control ball.

---

## 5. OEM Background Keep-Alive & Game-Booster Pitfalls

Aggressive Android OEM battery managers and built-in game boosters cause 90% of mid-run disconnects, 15 FPS virtual-display throttling, and dropped background touches. Apply **both** rules below for your phone brand: keep **PetitMeow + Shizuku** unrestricted, and **remove *Petit Planet* from the ROM's Game Space / Game Turbo** so the OS stops hijacking focus from the virtual display.

| Brand / OS | Keep PetitMeow & Shizuku Alive | Prevent *Petit Planet* Virtual-Display Interference |
| :--- | :--- | :--- |
| **Xiaomi / Redmi / POCO** (HyperOS / MIUI) | 1. **App info -> Battery saver -> No restrictions**, and enable **Autostart**.<br>2. **Security -> Battery -> Additional settings -> Clear cache when device is locked -> Never**.<br>3. Lock both cards in Recents. | 1. Open **Security -> Game Turbo** and remove *Petit Planet* from Game Turbo.<br>2. Set *Petit Planet* Battery saver to **No restrictions** and enable **Autostart**. |
| **Huawei / Honor** (HarmonyOS / EMUI / MagicOS) | 1. **Settings -> Apps -> App launch**: turn off **Manage automatically** for PetitMeow & Shizuku, then enable **Auto-launch**, **Secondary launch**, and **Run in background**.<br>2. Turn off **Smart resolution** in Display settings.<br>3. Plug in power (or keep Accessibility enabled) for long screen-off runs. | 1. Remove *Petit Planet* from **AppAssistant / Game Manager -> Game Space**.<br>2. Switch *Petit Planet* in **App launch** to manual with **Auto-launch**, **Secondary launch**, and **Run in background** enabled. |
| **OPPO / OnePlus / Realme** (ColorOS) | 1. **App info -> Battery usage**: enable **Allow background activity**, **Auto-launch**, and **Associated launch**.<br>2. Enable **Disable permission monitoring** in Developer options.<br>3. Turn on **Virtual Display Focus Boost** in PetitMeow Settings. | 1. Remove *Petit Planet* from **Games / Game Space -> Game management**.<br>2. Allow background activity and **Auto-launch** for *Petit Planet*, and lock its card in Recents after opening once. |
| **vivo / iQOO** (OriginOS / FuntouchOS) | 1. **Settings -> Battery -> Background power consumption management**: set PetitMeow & Shizuku to **High background power usage**.<br>2. **iManager -> App manager -> Permissions**: enable **Autostart** and **Associated startup**. | 1. Open **Settings -> Ultra Game Mode** (or **Game Box -> Game Management**) and toggle off *Petit Planet*.<br>2. Allow **High background power usage** for *Petit Planet*. |
| **Samsung** (One UI) | 1. **App info -> Battery -> Unrestricted**.<br>2. **Settings -> Battery -> Background usage limits**: remove from **Sleeping** and **Deep sleeping apps** (add to **Never auto sleeping apps**).<br>3. China ROMs: **Smart Manager -> Auto-run apps -> Allow**. | Set *Petit Planet* Battery to **Unrestricted**, keep it out of Sleeping / Deep sleeping lists, and allow it in **Smart Manager -> Auto-run apps** on China ROMs. |
| **Lenovo / RedMagic / Meizu** (ZUI / MyOS / Flyme) | Enable **Autostart** & **Associated startup**, set Battery to **Unrestricted**, and turn off **Background freeze** and lock-screen cleanup. | Remove *Petit Planet* from **Game Assistant / Competitive Mode** and disable power-saving background freeze for the game. |

> [!TIP]
> When you enable a timed rule in PetitMeow's **Task Scheduler**, the built-in `AutoStartHelper` can jump straight to your OEM's hidden autostart management activity (with safe fallback to App Info if the ROM hides the activity).

---

## 6. Virtual Display Modes, Live Preview & Screen-Off Operation

With Shizuku or Root connected, you can tune how the background virtual display behaves under **Settings** and **Tasks**:

- **Virtual Display Backend (`Settings -> Virtual display mode`)**:
  - **`Auto (Legacy first)` (Default)**: Tries `Legacy` virtual display creation first and falls back to Android's `VirtualDeviceManager` (`VDM`) if needed.
  - **`Legacy`**: Preserves standard `SurfaceControl` / `DisplayManager` virtual-display behavior.
  - **`VDM (experimental)`**: Strictly requests an independent display group via `VirtualDeviceManager` with no fallback.
- **Screen-Off Lock vs Pure-Black OLED Screensaver**:
  - If your ROM grants an independent display group, tasks keep running even when you press the physical power button to lock the phone.
  - If the run log reports **Compatibility mode (`landed in main group 0`)**, locking the physical screen pauses the virtual display. Leave the phone unlocked and tap PetitMeow's **Pure-Black OLED Screensaver** instead to blank OLED pixels and block pocket touches at near-zero display power.
- **Huawei / HarmonyOS API 31 Untrusted-Focus Downgrade**: Certain Android 12 / HarmonyOS builds reject independent-focus virtual displays, causing background taps to contend with the main screen. When PetitMeow displays the downgrade banner at the top of **Tasks**, follow it to run in foreground mode or switch to a device/emulator with full virtual-display support.
- **Disable Live Preview (`Tasks -> Quick Options -> Auto Settings`)**: Shown while background mode is active. Turning Live Preview off stops preview frame blitting and touch-overlay rendering inside PetitMeow UI, cutting GPU heat and battery drain while background vision and touch execution continue at full speed. Tap **Restore** on the banner anytime to bring the video feed back.
- **Interactive Preview, Floating Keyboard, Migration & PiP**:
  - Tap, swipe, or zoom directly inside the live preview pane; open the draggable edge-snapping **floating keyboard** to type gift codes or chat messages into the virtual display.
  - Tap **Migrate to Primary Screen** to move the running game session back onto your physical screen without restarting the app.
  - Returning to the Android home screen can pop out a **Picture-in-Picture (PiP)** monitor window.
- **Anti-15fps Virtual Display Focus Boost**: ColorOS and HyperOS often throttle unfocused virtual displays to 15 FPS. Enable **Virtual Display Focus Boost** in Settings to keep capture steady at 30 FPS.

---

## 7. Accessibility Auto-Degradation Details

Because `AccessibilityService.dispatchGesture()` crosses Android Binder IPC and queues strokes asynchronously, `PETIT_BACKEND_MODE=accessibility` automatically adjusts five runtime behaviors to prevent stuck gestures and line snaps:

1. **Foreground-Only Execution**: Virtual-display requests automatically fall back to `Display #0` with an explanation notice.
2. **Relaxed Fishing Red-Line Pulse**: Switches high-tension pulses from `45ms / 115ms` to `85ms / 195ms` and lifts the virtual finger during frame reads so gesture queues never back up.
3. **Segmented Single-Finger Patrol**: Multi-touch patrol tasks (coastal, river, pond, and bazaar bridge fishing; coastal pickup; beacon navigation) alternate joystick steps (`260ms`) with stop-to-turn camera drags.
4. **API 26+ Continuous Stroke Cancellation**: Long-press reeling uses `StrokeDescription(..., willContinue = true)` and cancels active strokes immediately on task stop, timeout, or emergency stop.
5. **Minimap & Map-Zoom Safeguards**: Hides the `Display #0` FloatingX overlay so it cannot block its own screenshots, and pauses `8 seconds` during `PetitIslandMapInit` / `PetitIslandMapUpdate` so you can pinch-zoom the world map out manually (or skip the wait with `MapInit_AssumeMinZoom`).

---

## 8. Hardware Emergency Stop & `TouchGuard` Safety

- **Hardware-Key Emergency Stop**:
  - Press **Volume Down** while PetitMeow is running a task for an immediate stop.
  - With **PetitMeow Accessibility Service** enabled, press **Volume Up + Volume Down together within `300ms`** from any app or full-screen game to trigger `stop()`, cancel active gestures, and display a confirmation toast.
- **RAII `TouchGuard` Contact Release**: Every touch-down, drag, and multi-touch pinch inside `libpetit_agent.so` is wrapped in C++ RAII `TouchGuard`. Normal completion, task errors, thermal pauses, and emergency stops all release contacts `0..4` cleanly so virtual fingers never stay pressed.
