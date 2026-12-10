# 崩溃报告：`libpetit_agent.so` 原生崩溃（2026-12-10）

给 NEON 的修复任务书。所有地址都已符号化，证据在 `logs/`（git 忽略）。

---

## 0. 一句话结论

`PetitCoastalFishing` 跑到 1~3 分钟后，`libpetit_agent.so` 在 **`petit::scan_360_in_place`** 里 SIGSEGV，故障地址 **`0xb400000140`**。
把它按 64 位拆开正好是 **`低32=320`、`高32=180`** —— 也就是 `ImageView` 的 `width_`/`height_` 两个相邻 `int` 被当成了一个 `uint8_t*` 指针解引用。

同一份代码还有第二个症状：进程退出时 `main` 线程报 **`stack corruption detected (-fstack-protector)`**，检测点在 **`petit::nav::evaluate_ocean_with_surf`**。

两者指向同一个根因：**有代码把一个 24 字节的 `ImageView` 按错误布局读取，或按指针传递了非指针数据**。

---

## 1. 环境

| 项 | 值 |
|---|---|
| 设备 | realme RMX3888，Android 16 / API 36，arm64-v8a，Magisk root |
| 包名 | `io.github.huanxin886.petitmeow` |
| 分支 | `future/p0-hardening` |
| 触发任务 | `PetitCoastalFishing`（海钓巡海） |
| 运行方式 | MaaFramework 虚拟屏 `MaaFwVirtualDisplay`（1280×720） |
| 补丁版本 | `petitmeow-modified-code (1).zip`（26 文件，含新增 `water_vision.{hpp,cpp}`、`AbiCompatibility.kt`） |
| 存活时长 | 崩溃进程 uptime **105s**（另两次约 60s、150s） |

---

## 2. 三次崩溃

### 2.1 `tombstone_00` @ 21:32:06 —— SIGSEGV

```
signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x000000b400000140
Abort message: (无)
pid 20305, tid 20320, name libpetit_agent.
Process uptime: 105s
BuildId: 60950cea664323538afea1de6048c1da1b93bbb0   ← 已 strip 的旧 .so
```

回栈（`libpetit_agent.so` 部分已符号化，见 §3）：

```
#00 pc 0x17c070  scan_360_in_place(...)
#01 pc 0x1767b4  run_coastal_fishing(...)
#02 pc 0x063c68  act_coastal_fishing(...)
#03 pc 0x176da0  AgentServer::handle_action_request(json::value const&)+4568   [libMaaAgentServer.so]
#04 pc 0x173d90  AgentServer::handle_inserted_request(json::value const&)+92
#05 pc 0x129c54  Transceiver::dispatch_inserted_request(json::value const&)+172
#06 pc 0x172144  AgentServer::request_msg_loop()+448
```

寄存器关键值：

```
x0  000000b400000140   ← 故障地址，也是被解引用的"指针"
x1  0000000000000000
x2  00000077cf5fb000   ← 有效堆指针（mask_small）
x5  00000077cf5fb708   ← 同一区域，x5-x2 = 0x708 = 1800
x9  3ff12d8732d29b22   ← double 1.0735...（某个 ratio）
x10 0000000000000200   ← 512
x11 00000000000000b4   ← 180
x12 0000000000000060   ← 96
x22 4064a00000000000   ← double 165.0 = desired_offset_px 默认值
lr  00000055f2f14064
pc  00000055f2f14070   ← pc-lr = 0xC，bl 返回点
=> .so 基址 = 0x55f2f14070 - 0x17c070 = 0x55f2d9800000
=> x20 = 0x55f2dab44e，偏移 0x1b44e（代码段内）
```

栈内存快照（`memory near x24`，栈地址 `0x77ccffdcb0`）：

```
00000077ccffdcb0 000000b400000140 0000000000000001
```

即 **栈上存着一对 `{0xb400000140, 1}`**，`x0` 正是从这对里加载的。长度 1，data 指针是那个假地址。

### 2.2 `tombstone_01` @ 21:44 —— SIGSEGV，同一处

```
signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x000000b400000140
BuildId: 1f6aa6e4b864cb465a38c6762a464a40b67b045f
#00 pc 0x17c08c  （比 tombstone_00 多 0x1c）
#01 pc 0x1767d0
#02 pc 0x063c68  ← 与 tombstone_00 完全相同
```

**两次故障地址逐字节相同（`0xb400000140`）**，说明这不是随机野指针，而是**每次都写入同一个确定的值**。

### 2.3 `tombstone_02` @ 21:50 —— SIGABRT，栈保护

```
signal 6 (SIGABRT), code -1 (SI_QUEUE), fault addr --------
Abort message: 'stack corruption detected (-fstack-protector)'
BuildId: 61b60a3d5237dfca8d5b23780aae7bc3d04534f3
```

崩溃线程回栈：

```
#00 pc 0x08968c  bionic  abort+160
#01 pc 0x0b048c  bionic  __stack_chk_fail+24
#02 pc 0x24c6ac  libpetit_agent.so   ← 栈被写坏的位置
```

主线程回栈（进程退出路径）：

```
#00 pc 0x0afda0  bionic  syscall+32
#01 pc 0x09ade8  bionic  pthread_join+240
#02 pc 0x0e05ac  libc++_shared  std::__ndk1::thread::join()+32
#03 pc 0x172720  libMaaAgentServer  AgentServer::join()+376
#04 pc 0x130e9c  libMaaAgentServer  MaaAgentServerJoin+256
#05 pc 0x05f924  libpetit_agent.so  main
#06 pc 0x082b04  bionic  __libc_init+124
```

---

## 3. 符号化结果

**旧构建用 `-Wl,--strip-all`，只能得到裸偏移。** 已改成 `-Wl,--strip-debug`（保留 `.symtab`/`.dynsym`），`agent/CMakeLists.txt:145`。

之后用 NDK `llvm-addr2line -f -C -e libpetit_agent.so` 逐地址反查：

| 偏移 | 符号 |
|---|---|
| `0x17c070` | **`petit::(anonymous namespace)::scan_360_in_place`**`(petit::TaskContext&, petit::VirtualJoystick&, petit::nav::NavSession&, double, bool, petit::OceanSide&, double, petit::CoastalSegmenterAI const*, bool, double)` |
| `0x1767b4` | **`petit::run_coastal_fishing`**`(petit::TaskContext&, petit::PatrolFishingConfig const&)` |
| `0x063c68` | **`(anonymous namespace)::act_coastal_fishing`**`(MaaContext*, long, char const*, char const*, char const*, long, MaaRect const*, void*)` |
| `0x24c6ac` | **`petit::nav::(anonymous namespace)::evaluate_ocean_with_surf`**`(petit::ImageView const&, petit::CoastalSegmenterAI const*, petit::CoordMapper const*)` |
| `0x05f924` | `main` |

崩溃链：

```
AgentServer::handle_action_request
  └─ act_coastal_fishing            maa_agent_main.cpp
      └─ run_coastal_fishing        task_patrol.cpp
          └─ scan_360_in_place      task_patrol.cpp     ← SIGSEGV @ 0xb400000140
```

---

## 4. `0xb400000140` 是什么

按 64 位拆两个 32 位：`(0xb4 << 32) | 0x140` = **`{低32 = 320, 高32 = 180}`**。

`petit::ImageView` 的内存布局（`agent/include/petit/image.hpp:81`）：

```cpp
const std::uint8_t* data_ = nullptr;   // offset 0,  8 字节
int width_  = 0;                       // offset 8,  4 字节
int height_ = 0;                       // offset 12, 4 字节
int channels_ = 0;                     // offset 16, 4 字节
int stride_ = 0;                       // offset 20, 4 字节
```

`320` 和 `180` 就是 **`mask_small` 的宽高**（720p 图的半分辨率灰度掩膜）。

**从 `ImageView` 的 offset 8 开始按 8 字节指针读，拿到的就是 `0xb400000140`。**

交叉验证：寄存器 `x11 = 0xb4 = 180`、`x12 = 0x60 = 96`、`x10 = 0x200 = 512`、`x22 = 165.0`（`desired_offset_px` 默认值）、`x9 = 1.0735`（某个 ratio），全部落在 `scan_360_in_place` 的形参与局部变量上。栈上那对 `{0xb400000140, 1}` 是一个 `{ptr, len}` 组合。

**所以：某次调用把 `(width, height)` 当成了 `(data_ptr)`，且长度算作 1。**

---

## 5. 已在本机修掉的两个问题

### 5.1 `ActionSession` 成员初始化顺序（真实 UB，已修）

`agent/src/maa_agent_main.cpp`，`nn_fish` 构造时传 `&mapper`，但 `mapper` 声明在 `nn_fish` **之后**，初始化列表里 `mapper(...)` 也排在 `nn_fish(...)` 之后 → **`nn_fish` 拿到的是一个尚未构造的 `CoordMapper` 的地址**。

修法：把 `petit::CoordMapper mapper;` 的声明移到 `MaaNeuralFishProvider nn_fish;` 之前，初始化列表同步换序。

```cpp
// 修前
MaaNeuralFishProvider nn_fish;
petit::CoordMapper mapper;
...
: nn_fish(ctx, tasker, ..., &mapper),
  mapper(1280, 720, rt.safe_insets) {

// 修后
petit::CoordMapper mapper;
MaaNeuralFishProvider nn_fish;
...
: mapper(1280, 720, rt.safe_insets),
  nn_fish(ctx, tasker, ..., &mapper) {
```

### 5.2 沙滩守护掉头导致越走越深入内陆（已修）

`agent/src/task_patrol.cpp`，沙滩守护分支里 `run_map_nav_to_coast()` 返回 `NotRun` 且 `!one_way` 时调用 `do_turn_around()`（180° 掉头），把"面朝海"变成"背对海"，从而每轮都往内陆多走一截。实测离岸距离 `230px → 228px → 418px`。

修法：改用 `return_seaward_after_bypass(...)`，并给足 6.0 秒（原来 2.4 秒刚走 1~2 格就停，4 秒后又被守护拦下，形成往复）。

---

## 6. 待 NEON 排查的高危点

按可能性排序，每条都请给出结论（真 bug / 排除），不要跳过。

### P0-1 `ImageView` 与 `Rect` 的跨函数传递

`0xb400000140` 的成因是布局错位。请系统检查 `water_vision.{hpp,cpp}`（本次新增）里所有接收 `ImageView`/`Rect` 的接口：

- 有没有按值传递大结构后又取成员的旧指针
- 有没有把 `ImageView` 存进 `std::vector`/容器后在 `resize` 时失效
- 有没有 `reinterpret_cast` / `memcpy` / union 把这些结构当字节块搬运

重点看 `agent/src/water_vision.cpp` 全文，以及 `agent/include/petit/water_vision.hpp` 的接口边界。

### P0-2 `scan_360_in_place` 的 `stage_specs` 与 `ScanExitGuard`

`agent/src/task_patrol.cpp:1394`。

`ScanExitGuard` 通过引用持有 `ctx_ref`、`stick_ref`、`raised_ref`（`raised_dy_total`，局部 `double`）。析构时 `restore_pitch_now()` 会调用 `stick_ref.drag_camera(...)`。

- `stage_specs` 是 `std::vector<PitchStage>`，`{180.0, 0.30}` / `{90.0, 0.38}`
- `x11 = 180` 与 `stage_specs[0].raise_dy` 对上
- 请确认 `for (const auto& stage : stage_specs)` 内部没有对 `stage_specs` 做 `push_back`/`erase`（会让引用失效）
- 请确认 `exit_guard` 的 `ctx`/`stick`/`raised_dy_total` 三个引用在整个函数生命周期内都有效

### P0-3 `evaluate_ocean_with_surf` 的栈检测点

`agent/src/nav/coast_navigator.cpp:331`。

源码本身是值语义，没有裸数组。但 `__stack_chk_fail` 就在这个函数返回时触发，说明**有别的代码写坏了它的栈帧**（canary 由被调用链上更早的越界写入破坏，恰好在这里被发现）。

- 该函数调用的 `segment_coastal_scene`、`extend_ocean_with_surf`、`count_nonzero`、`ahead_horizon_ocean_ratio`
- 特别是 `extend_ocean_with_surf`（`coastal_contour.cpp`，本次被大改，67 KB）
- `SurfAwareOceanCheck` 里的 `Image effective_mask` 是堆分配，本身不占栈；但如果某个返回 `ImageView` 的地方引用了局部 `Image` 的存储，就会在函数返回后悬空

### P1-1 `count_nonzero` 的 `Rect` 参数是否越界

`compute_ocean_scan_ratio`（`coastal_contour.cpp:822`）里 `count_nonzero(ocean_mask, {0, y0, ow, oh - y0})`。`y0` 已 `clamp(…, 0, oh-1)`，`oh-y0 >= 1`，`Rect::clamped` 也安全。**这条初步排除，但请复核 `count_nonzero` 的 ROI 实现是否对所有调用方都做 clamp。**

### P1-2 `ActionSession` lambda 捕获 `this`

`agent/src/maa_agent_main.cpp`，`ActionSession` 构造里：

```cpp
task_ctx.request_task_stop = [this]() { ... MaaTaskerPostStop(tasker); };
task_ctx.is_stopping = [this]() { ... MaaTaskerStopping(tasker) ... };
```

`ActionSession` 是 `run_guarded` 的栈局部对象，每次 MaaFramework 调 action 都会重建。`task_ctx` 的引用只在 `run_guarded` 作用域内传递。

请确认：**没有任何任务把 `TaskContext*` 存到比 `ActionSession` 更长的生命周期**（例如成员、静态变量、线程）。否则 lambda 里的 `tasker` 是野地址。

### P1-3 `stage_specs` / `out_side` 引用别名

`scan_360_in_place` 的 `OceanSide& out_side` 全部写入点：

```
task_patrol.cpp:1589  out_side = det_ext;
task_patrol.cpp:1594  out_side = det_raw;
task_patrol.cpp:1597  if (out_side == OceanSide::None)
task_patrol.cpp:1598  out_side = (scan_sign > 0.0) ? OceanSide::Left : OceanSide::Right;
```

`OceanSide` 是 `enum class { None, Left, Right }`。请确认所有调用点传的都是**真实存在的 `OceanSide` 左值**，没有从临时对象/解引用失效容器取地址的。

调用点（`task_patrol.cpp`）：`2601, 2921, 2924, 2927, 2969, 3699, 3730, 3734, 3791, 4133`。注意 `2969` 传的是 `probe_side`，请确认它在那一次调用前后没有被移动/重置。

---

## 7. 复现方式

```
# 1. 装机
adb install -r app\build\outputs\apk\debug\app-debug.apk

# 2. 拉 MCP 服务（需 su）
adb shell "su -c 'am start-foreground-service -n io.github.huanxin886.petitmeow/com.aliothmoon.maafw.mcp.McpControlBridgeService'"
adb forward tcp:18421 tcp:18421

# 3. MCP 建虚拟屏 + 进游戏
POST http://127.0.0.1:18421/mcp
  tools/call manage_virtual_display {"action":"create","preset":"720P"}
  tools/call manage_virtual_display {"action":"launch_app","package_name":"com.miHoYo.Planet","force_stop":true}
  tools/call start_task {"task":"PetitStartApp","timeout_seconds":600}

# 4. 跑海钓，等 1~3 分钟
  tools/call start_task {"task":"PetitCoastalFishing","timeout_seconds":1800}
```

`logs/` 目录（git 忽略）里已有的现场：

- `tombstone_00.txt` / `tombstone_01.txt` / `tombstone_02.txt` —— 完整 tombstone
- `crash-buffer.log` —— logcat crash buffer 全量
- `crash-grep.log` —— SIGSEGV / FATAL 的行号索引
- `speed-test.log` —— 崩溃前的任务时间线

---

## 8. 定位手法（避免下次又只能看裸地址）

**不要让 `.so` 被 `--strip-all`。** `agent/CMakeLists.txt:145` 已改为 `--strip-debug`：

```cmake
if (CMAKE_BUILD_TYPE STREQUAL "Release")
    # --strip-all 会把符号表也剥掉，tombstone 里只剩裸偏移，无法定位崩溃。
    # 只去 debug_info，保留 .dynsym/.symtab，然后用 llvm-addr2line 反查。
    target_link_options(petit_agent PRIVATE -Wl,--strip-debug)
endif()
```

代价：`libpetit_agent.so` 从 2.73 MB 涨到 3.22 MB，符号数 1 → 3425。APK 从 177.3 MB 到 180.8 MB。

反查命令：

```powershell
$ndk = "$env:LOCALAPPDATA\Android\Sdk\ndk\29.0.13599879\toolchains\llvm\prebuilt\windows-x86_64\bin"
& "$ndk\llvm-addr2line.exe" -f -C -e agent\build-android-arm64\libpetit_agent.so 0x17c070
```

若 `addr2line` 返回 `??`，用 `llvm-nm --defined-only` 按地址排序找最近的符号，再比对下一个符号确定函数跨度。

---

## 9. 这一轮没做完的

- 崩溃修复后**没跑完 20 分钟速度实测**（进程在 21:50 崩了），所以**没有新的上鱼速率数字**。上一轮已知 ~42 条/小时，目标 100 条/小时。
- 沙滩守护改朝海走后，实测日志里距离在 `131~166px` 振荡、掉头 0 次，但**还没验证能不能稳定走到可抛竿的沙滩**。
- 模拟器「设置页底部选项不可见」的 UI 问题仍未处理。

---

## 10. 交付要求

修完请回：

1. 每个 P0/P1 的结论（真 bug / 已排除），带 `文件:行号`
2. 根因一句话
3. 改了哪些文件、每个改动的原因
4. 本地跑过哪些验证（`agent/build-host/petit_agent_tests.exe` 基线是 159 passed / 0 failed）
5. 若无法确定根因，请给出下一步需要的诊断信息（例如要开哪个 sanitizer、要加什么日志点）
