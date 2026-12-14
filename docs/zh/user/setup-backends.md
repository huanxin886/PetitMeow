# 后端配置与降级说明（Setup Backends）

**简体中文** · [English](../../en/user/setup-backends.md) | [返回首页](../../../README.md) · [用户手册](manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

PetitMeow 支持 **三种触控与截屏后端**，可在 App **设置页 → 运行后端** 中随时切换：

1. **Shizuku（无线调试 / ADB）** — **推荐**
2. **Root**
3. **无障碍服务 + MediaProjection（免 Root / 免 Shizuku）**

---

## 1. 能力与行为对比

| 项目 | Shizuku | Root | 无障碍 + MediaProjection |
| :--- | :--- | :--- | :--- |
| 运行权限 | `shell`（UID 2000） | `root` 降权托管 | 普通应用进程 |
| 前台模式 | 支持 | 支持 | 支持 |
| 后台虚拟屏（720P / 1080P） | 支持（Android 10+） | 支持（Android 10+） | **不支持**（自动回落/提示仅前台） |
| 触控通道 | `MaaAndroidNativeController` | `MaaAndroidNativeController` | `MaaCustomController` + `dispatchGesture` |
| 钓鱼红线脉冲 | `45ms` 按住 / `115ms` 松开 | `45ms` 按住 / `115ms` 松开 | **自动降级 `85ms` 按住 / `195ms` 松开** |
| 多指并发 | 最多 5 触点（`contact 0..4`） | 最多 5 触点（`contact 0..4`） | 分段续接笔画（队列去重防堆积） |
| 环境变量 `PETIT_BACKEND_MODE` | `shizuku` | `root` | `accessibility` |

---

## 2. 通用前置准备（所有后端均需完成）

1. **通知权限**：Android 13+ 需允许通知，用于前台保活服务进度与急停提示。
2. **电池优化白名单**：将 PetitMeow 设为「不受限制 / 无限制」，避免挂机期间被系统杀后台。
3. **悬浮窗权限（前台模式 / 校准模式）**：允许「显示在其他应用上层」，以展示悬浮球与快速进入校准页。
4. **后台虚拟屏与多服包名配置**：若使用虚拟屏模式，需先在任务列表勾选 **「启动并进入星布谷地」（`PetitStartApp`）**，否则虚拟屏内不会出现游戏画面。现支持通过全局选项 **`Game_ClientServer`** 一键切换 **官服（`com.miHoYo.Planet`，默认）/ B 服（`com.miHoYo.Planet.bilibili`）/ 国际服（`com.HoYoverse.Planet`）/ 自定义包名（`Game_CustomPackage`）** 并自动联动启停与岛屿/蓝图任务（单任务仍可独立覆盖）。该任务会在拉起后自动串联 `PetitStartGame` 点击「开始游戏」「进入游戏」，连续 2 帧确认进入主世界 HUD 后才算完成。

---

## 3. 各后端配置步骤

### 3.1 Shizuku（推荐，Android 11+ 免电脑）

1. 安装并打开 [Shizuku](https://shizuku.rikka.app/)。
2. 在手机「设置 → 关于手机」连续点击版本号开启 **开发者选项**。
3. 进入「开发者选项」开启 **无线调试**（部分机型需同时开启「USB 调试（安全设置）」或「禁止权限监控」）。
4. 按 Shizuku 指引完成 **配对码配对** 并点击「启动」。
5. 打开 PetitMeow，选择 **Shizuku** 后端并在弹窗中点击「始终允许」，等待状态变为已连接。

> 若手机为 Android 9 / 10 或重启后无线调试失效，可通过电脑运行 Shizuku 提供的 `adb` 启动命令恢复。

### 3.2 Root

1. 确保设备已安装 Magisk / KernelSU / APatch 等 Root 管理器。
2. 打开 PetitMeow，在设置页切换后端为 **Root**。
3. 在 Root 管理器弹窗中授予 PetitMeow 超级用户权限，等待特权服务连接成功。

### 3.3 无障碍服务 + MediaProjection（零提权）

1. 打开 PetitMeow，在设置页切换后端为 **无障碍（仅前台）**。
2. 前往系统 **设置 → 无障碍 → 已下载的应用**，开启 **PetitMeow 辅助服务**（Android 13+ 侧载 APK 若提示「受限设置」，请先在「应用信息 → 右上角菜单 → 允许受限设置」解锁）。
3. 点击开始任务或打开校准抓拍时，系统会弹出 **录屏/投屏授权（MediaProjection）**：
   - **Android 14–16 注意**：请选择 **「整个屏幕」**（不要选「单个应用」），否则悬浮球切换或弹窗时截屏可能中断；每次重启服务后系统会重新请求一次授权，属于 Android 系统安全限制。
4. 切回《星布谷地》前台画面，通过悬浮球启动任务。

---

## 4. 无障碍模式自动降级说明

由于 Android `AccessibilityService.dispatchGesture()` 存在系统 IPC 调度延迟且不支持 45ms 级高频连续短脉冲，当 `PETIT_BACKEND_MODE=accessibility` 时，Agent 与宿主会自动执行以下保护：

- **仅允许前台模式**：选择后台虚拟屏时自动提示并回退到前台模式。
- **钓鱼红线保守脉冲**：将按住/松开周期从 `45ms / 115ms` 自动放宽至 `85ms / 195ms`，并在抓帧期间全程保持松手，避免手势队列堆积导致断线或无法及时停手。
- **多指巡逻自动降级**：海岸 / 河道 / 绕桥钓鱼、定时自动赶海与信标寻路在 Shizuku / Root 下支持虚拟摇杆 + 视角滑动 + 动作并发多指；无障碍模式下自动降级为分段单指短步走与停步转视角，绝不发送冲突并发触点。
- **手势续接与急停清理**：长按收线采用 API 26+ `StrokeDescription(..., willContinue=true)` 分段续接；任务停止、异常或触发急停时立即取消活跃笔画。
- **小地图悬浮窗与建图缩放降级**：无障碍前台模式下自动禁用并关闭 `Display #0` 上的 **FloatingX 透明悬浮小地图**（仅 Shizuku / Root 后台虚拟屏启用）；执行 `PetitIslandMapInit` / `PetitIslandMapUpdate` 时无法自动双指捏合，会暂停提示手动双指缩放到最小地图视角后再继续。

> 如需在大型/稀有鱼高张力红线下获得更稳定的控线表现，或需要后台虚拟屏挂机，建议切换至 **Shizuku** 后端。

---

## 5. 急停与触点安全机制

- **RAII `TouchGuard` 触点保护**：Native Agent 所有按下/滑动/长按触控槽均由 `TouchGuard` 生命周期托管，任务结束、异常、超时或急停时必然自动释放全部活跃触点，防止虚拟摇杆卡死或长按不抬手。
- **音量键急停**：启用辅助服务后，在任务运行期间（`isBusy`）**300ms 内同时按下音量上键 + 音量下键**，会立即调用 `stop()` 终止任务、释放全部触点并弹出提示。
