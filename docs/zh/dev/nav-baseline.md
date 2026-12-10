# PetitMeow 寻路算法与速度基准现状（可核对事实清单）

> **核对基线**：分支 `future/p0-hardening`，HEAD `aab2c5c`（`tune(agent): sprint 速度按真机实测比例校准到 1.82 tiles/s`）。
> **方法**：只读静态核对（`git grep` / `Select-String` / 逐文件阅读）；未启动游戏、未连接设备、未改动任何代码（本文件除外）。
> **行号**为写作时的快照。⚠️ 审计过程中工作区有并发改动（见下），关键项同时给出**可 grep 的锚点文本**，行号漂移时以锚点为准。

### 审计期间观察到的工作区漂移（复核前必读）

| 文件 | 变化 | 说明 |
| :--- | :--- | :--- |
| `agent/src/nav/bpp_map_rebuild.cpp` | 1911 → 2339 → 2343 行；**同长度下 md5 仍在变** | **untracked（`??`）**，`git grep` 默认搜不到它；行号请按锚点文本复核 |
| `agent/include/petit/nav/bpp_map_rebuild.hpp` | untracked，330 行 | 同上 |
| `agent/src/nav/task_nav_actions.cpp` | 845 → 954 → 989 行（**仍在变**） | 新增 `BppTerrainProbe` / `RebuildTier` 四档逻辑 |
| `agent/src/nav/island_cache.cpp` | 1186 → 1212 行 | 新增 `rebuild_tier` / `terrain_only` 字段读写 |
| `agent/include/petit/nav/nav_types.hpp` | 384 → 393 行 | `CalibrationData` 段落在 298–311 |

> 因此 `git grep -n "…" -- agent` 会漏掉 `bpp_map_rebuild.*`；核对请用 `Select-String`（或 `git grep --untracked`）。
> 本文件里凡指向 `bpp_map_rebuild.cpp` 的行号，请按同行给出的锚点文本定位（该文件在本轮审计中至少被改过两次）。

---

## 0. 先修正四条前提

任务描述里的几个"已知现状"，核对结果如下，其中**第 3 条在审计期间刚刚落地**（所以初次检索没命中）：

| 待核对的说法 | 核对结果 | 证据 |
| :--- | :--- | :--- |
| 日志 `高程导航已启用：…跳边 N 条` | **全仓不存在**。`git grep -n "高程"` 零命中（含 docs/、app/）；`git log --all -S"高程"` 零命中，历史上从未有过 | — |
| "坡度/台阶信息缺失，寻路退回纯 2D"的判定 | **不存在**。代码里没有坡度/台阶量，也没有对应分支 | — |
| 有"四档降级链" | **存在，但它叫 `bpp::RebuildTier`，与高程无关**：`A+B`（视觉+游戏缓存地形）> `A`（仅视觉）> `B`（仅缓存地形）> `Original`（都不可用）。详见 §1.7 | `bpp_map_rebuild.hpp:47`；`bpp_map_rebuild.cpp:588-593`；`task_nav_actions.cpp:604` |
| `island_cache` 有 `DEFAULT_CALIBRATION v_walk_px_s = 58.0` | **不存在**。`git grep -n "v_walk_px_s"` 零命中。`island_cache.cpp` 里没有任何速度默认值，只有 `save/load_calibration` 的纯序列化 | `island_cache.cpp:973-1005` |
| `island_cache.cpp` 里 `1295/735` | **存在，且就是 1280×720 + 15px 硬编码** | `island_cache.cpp:1178` |
| `chunk 16 格` | **全仓无 chunk 概念**（只命中 PNG IDAT / zlib 分块） | — |
| `deg_per_camera_px` = 0.20 / 0.24 / 0.25 并存 | **成立，而且是四处**（0.25/0.24/0.20/0.125），钳位点 **7 处** | §3.2 |

> 唯一与"高程"沾边的是 `TerrainModel::elevation`（NVDB 高度分 4 档），但它**在进入寻路前就被丢弃**：`terrain_model_to_grid_data` 只读 `terrain/walkable/cliff_mask`（`bpp_map_rebuild.cpp:2014-2044`），不读 `elevation`。见 §1.4。

---

## 1. 算法地图

### 1.1 文件职责

| 文件 | 行数 | 负责什么 | 关键入口 |
| :--- | ---: | :--- | :--- |
| `agent/include/petit/nav/nav_types.hpp` | 393 | 全部数据结构：`GridCellKind`、`cell_base_cost`、`GridData`、`IslandMeta`（含 `rebuild_tier/terrain_only`）、`CalibrationData`、`Pose2D`、`Waypoint`、`GridEdge` | `cell_base_cost` `:97` |
| `agent/src/nav/route_planner.cpp` | 1298 | **A\* 本体**、边代价、软缓冲、跳跃失败封边、连通分量聚类 + NN + 2-opt TSP、4 邻域平路 A\*、16 方向走廊扫描 | `plan_path_astar` `:302` |
| `agent/include/petit/nav/route_planner.hpp` | 176 | `WeightedTraversableGrid::cell_cost` 内联、API 契约 | `cell_cost` `:40` |
| `agent/src/nav/nav_session.cpp` | 1124 | 会话编排：`plan_path_to`、`step_along_path`（路点推进器）、`maybe_reprobe`（M 图闭环）、在线速度/转角 EMA、`minimap_state.json` | `step_along_path` `:749` |
| `agent/src/nav/coast_navigator.cpp` | 1399 | **返海 4 档执行**、外海 flood-fill、**岸边选择的 Dijkstra**、`turn_camera_smooth`、`try_nav_shore_recovery` | `navigate_to_coast` `:820` |
| `agent/src/nav/pose_estimator.cpp` | 875 | 运动学 + 光流 VO 融合、`sanitize_calibration`、`ema_update_calibration`、定向开图拖拽、螺旋重定位 | `predict_and_fuse` `:529` |
| `agent/src/nav/island_cache.cpp` | 1212 | `grid.bin`(PMGD v1)/`pano_meta.json`/`calibration.json` 编解码、原子落盘、残图判定 | `is_degenerate_island_cache` `:1157` |
| `agent/src/nav/voxel_detector.cpp` | 3461 | 视觉建图：pano 像素 → `GridCellKind` 栅格（Cliff1/NarrowRiver 阈值全在这里） | `:2935-2944` |
| `agent/src/nav/task_nav_actions.cpp` | 989 | 三个 Action 入口、**`RebuildTier` 四档决策**、BPP 地形探测与对齐、栅格落盘 | `:128-260`, `:603` |
| `agent/src/nav/bpp_map_rebuild.cpp` | 2343 | 从游戏缓存（BTID 7 层 + NVDB）重建 `TerrainModel`（含 `elevation`）、转 `GridData`、terrain-only 落盘 | `terrain_model_to_grid_data` `:2010`；`save_terrain_only_island` `:2288` |
| `agent/src/nav/map_sweep_calib.cpp` | 1054 | 建图时的平地多速度标定（走/跑/慢走/转镜）→ `calibration.json` | `:786-984` |
| `agent/src/nav/task_woodcutting.cpp` | 593 | 砍树任务的寻路驱动（自带一份位姿记账） | `:312-425` |

### 1.2 A\* 的代价构成（逐项）

```
f(n) = g(n) + h(n)
g(n) = Σ_edges cell_cost(dst) × (is_diag ? √2 : 1.0)             route_planner.cpp:255
cell_cost(c) = base(kind) + soft_cost(c)        // 软代价只加在 Walkable 上
h(n) = octile: (dx+dy) + (√2−2)·min(dx,dy)      // 4 邻域退化为 dx+dy   :18-25
```

| 项 | 值 | 位置 | 说明 |
| :--- | :--- | :--- | :--- |
| `Walkable` | `1.0` | `nav_types.hpp:99-101` | 平地 / 道路 / 广场 |
| `Bridge` | `1.0` | 同上 | 木桥与平地同价，**过桥零惩罚** |
| `Cliff1` | `2.5`，`jump=true` | `nav_types.hpp:102`；`cell_requires_jump` `:116` | 1 层矮崖 |
| `NarrowRiver` | `3.5`，`jump=true` | `nav_types.hpp:104` | 可跳窄河 |
| `WaterDeep`/`Building`/`CliffHigh`/`Trunk`/`Blocked` | `+INF` | `nav_types.hpp:106-112` | 硬墙 |
| 贴崖/贴深水软缓冲 | 总计 `2.2`（+1.2） | `route_planner.hpp:17-21`；`route_planner.cpp:99-145` | 只改 `Walkable`，4 邻域判据，**绝不动 `Bridge`** |
| 夹缝软缓冲 | 总计 `4.5`（+3.5） | 同上 | `pinched = (has_l&&has_r)||(has_u&&has_d)`，向前看 2 格 |
| 对角线 | `× √2` | `route_planner.cpp:255` | 8 邻域；**禁穿角**：两正交邻居须可走（`:243`），且两正交边都不在黑名单（`:246`） |
| 4 邻域模式 | `allow_diagonal=false` | `route_planner.cpp:365` | 仅 `plan_flat_calibration_path`（`:1140`） |
| 会话封边 | `+INF` | `:237`；`record_jump_failure` `:258`；`block_jump_cell_edges` `:268` | 同一条无向边失败 **2 次**入黑名单（`route_planner.hpp:24`）；或一次封该格 8 邻边 |
| 队列 | `f` 同则比 `g`（更靠前优先） | `route_planner.cpp:347-352` | `std::priority_queue` + `greater` |
| 启发函数可采纳性 | ✅ 一致 | 最小边代价 1.0 / √2，与 octile 权重严格对应 | 不高估，closed 集合无需重开 |

**明确核对过、确实不存在的东西**：

- ❌ **没有时间维度**：所有代价都是几何 tile 长度 × 无量纲权重，没有一项由秒/米换算。
- ❌ **没有高程/坡度/台阶差**：`GridData` 只有 `cells`（格类）+ `soft_cost`，没有 z。
- ❌ **没有 chunk / 分块 / 空间哈希 / 分层图（HPA\*）**：`plan_path_astar` 每次全图分配 `g_score/parent/step_jump/closed` 四条 `O(w·h)` 数组（`:342-346`），`n = w×h`；也没有扩展节点上限（`while (!open.empty())`）。
- ❌ **没有面向目标的 Dijkstra 变体**：Dijkstra 只出现在 `find_nearest_shore_tile_filtered` 里选"最近岸格"（`coast_navigator.cpp:509-560`，单源全图，复用 `grid_.edge_cost`）。

### 1.3 除 A\* 之外的算法

| 算法 | 位置 | 用途 |
| :--- | :--- | :--- |
| 单源 Dijkstra（8 邻域，复用 `edge_cost`） | `coast_navigator.cpp:509-560` | 选岸，**替代纯欧氏距离**，避免冲向被宽河隔断的"假近岸" |
| Dijkstra 失败 → 欧氏扫描 | `coast_navigator.cpp:597-629` | 兜底（注释显式写明"兼容隔离合成图单测"） |
| 外海 flood-fill（形态学核 + 测地扩张） | `coast_navigator.cpp:60-160` | `outer_ocean_mask`，区分外海与内陆水潭；退化时 3×3 腐蚀 |
| 4/8 邻域连通分量聚类 | `route_planner.cpp:674-747` | TSP 前按"纯平地+木桥"分区，避免跨河/跳崖串点 |
| 最近邻 + 2-opt（开放路径） | `route_planner.cpp:821-876` | TSP 序；距离矩阵在目标 ≤ 40 时用 A\* 真实代价，否则退欧氏（`pair_cost` `:764`） |
| 4 邻域纯平 A\*（**第二份 A\* 实现**） | `route_planner.cpp:1140-1298` | 标定前迁址到开阔平地，严格禁跳禁斜 |
| 16 方向射线走廊扫描 | `route_planner.cpp:917-1042` | 找 ≥2 tile 全宽 Walkable、无跳跃、`cell_cost ≤ 1.25` 的标定直道 |

### 1.4 地形感知现状（关键结论）

**A\* 是"二维格类加权图"：地形只以 `GridCellKind` 一个离散标签进入代价，而标签本身由 2D 掩膜占比投票得来，不含任何高差测量。**

| 格类 | 生产规则（视觉建图） | 位置 |
| :--- | :--- | :--- |
| `Cliff1` | cliff-1 层像素占比 `≥ 0.20` | `voxel_detector.cpp:2935` |
| `CliffHigh` | cliff-high `≥ 0.25`，或"外海+内陆水各 ≥4%"（窄海堤/沙坝） | `:2936`, `:2942` |
| `NarrowRiver` | 水占比 `≥ 0.16` 且非宽水主导 | `:2937-2939` |
| `WaterDeep` | 水占比 `≥ 0.16` 且（宽水 `≥ 0.14` 或 宽水像素 ≥ 窄水像素） | `:2937-2939` |
| `Trunk` / `Building` | 树干 / 建筑掩膜 `≥ 0.22` | `:2940-2941` |
| `Bridge` | 桥掩膜 `≥ 0.14` 且像素 ≥ 24（**最后写入，保证连通**） | `:2943` |
| `Blocked` | 无效帧且有效率 `< 0.45` | `:2944` |

BPP 缓存地形路径的映射（`bpp_map_rebuild.cpp:2014-2044`，函数 `terrain_model_to_grid_data`）：
`CliffWall|cliff_mask → CliffHigh`、`Obstacle → Building`、`DeepOcean → WaterDeep`、**`ShallowWater → NarrowRiver`（即视为"可跳窄河"，`:2034-2035`）**、`Unknown|walk==0 → Blocked`。

**高程数据的实际命运（最值得注意的一条）**：

```
NVDB 高度 hv → level = hv>=1.50?4 : hv>=1.00?3 : hv>=0.30?2 : 1      bpp_map_rebuild.cpp:1915
             → TerrainModel::elevation[]                            bpp_map_rebuild.cpp:1964
             → ✗ terrain_model_to_grid_data 只读 terrain/walkable/cliff_mask，不读 elevation
                                                                    bpp_map_rebuild.cpp:2014-2044
```

- `elevation` 唯一下游用途是统计输出 `elevation_counts`（与 `meters_per_cell` 同一批 stats，`bpp_map_rebuild.cpp:2228` 附近）。
- 分档阈值 **0.30 / 1.00 / 1.50 m** 与实测跳跃净抬升 **0.6074 m / 峰值 0.7037 m** 完全不对齐：`level 2` 覆盖 0.30–1.00 m，横跨"跳得上/跳不上"的边界，代码不做区分。
- `kWorldGridMetersPerCell = 0.6`（`bpp_map_rebuild.hpp:24`）只在 `terrain_stats_json` 输出（`bpp_map_rebuild.cpp:2228`）与 `WorldGrid::world_position/grid_position`（`:607-614`，NVDB 解析用）出现，**导航数学里零引用**。

### 1.5 跳跃（跳边）建模现状

| 项 | 现状 | 位置 |
| :--- | :--- | :--- |
| 判定 | `requires_jump(dst)`，**只看目标格** | `route_planner.cpp:251` |
| 代价 | `2.5`/`3.5` ×（对角 √2）——**纯几何倍率，无固定时间项** | `route_planner.cpp:255` |
| 路点标记 | `Waypoint.jump` = "踏进这格要跳" | `route_planner.cpp:385-386` |
| 执行（多指） | 保持左摇杆不放，`contact 2` 按 `jump_button` `hold 0.05s` | `nav_session.cpp:942-943`；`virtual_joystick.cpp:376` |
| 执行（单指） | 先松摇杆再单指点跳 | `nav_session.cpp:942` |
| 跳跃后补时 | 多指保持推进时 `sleep_s(0.16)` 计入 `actual_move_dt` | `nav_session.cpp:945-948` |
| 画面提示兜底 | 只要出现黄色跳跃钮就按（`JumpPromptDetector`），节流 `0.55s` | `nav_session.cpp:805-813` |
| 失败封边 | 同边 2 次 → `+INF`；该格 8 邻边一次封死 | `route_planner.cpp:258-287` |
| 重规划 | 调用方在 `step_along_path` 返回 false 后重跑 `plan_path_to` | `task_woodcutting.cpp:425` |

**量化差距**：一次真实跳跃 0.95 s；在 2.989 m/s 步速下等价"绕行 2.84 m = 4.7 格（0.6 m/格）"。代价表给 `Cliff1 = 2.5` 格（1.5 m）、`NarrowRiver = 3.5` 格（2.1 m）——都**比实际跳一次便宜**，而且落地后回程不付代价（§4/A1）。

### 1.6 执行层（`step_along_path`）

`nav_session.cpp:749-1085`：

1. 终点判定 `≤ 0.85` 格（`kArrivalRadiusTiles` `:26`）
2. 路点推进 `≤ 0.65` 格（`kWaypointAdvanceRadiusTiles` `:27`）
3. `step_dt = clamp(dist_to_wp / max(0.5, v_walk), 0.12, 0.48)`（`:854`）——**这一步是速度模型的瓶颈，见 §4/A5**
4. 三分支：`|yaw_err|>55°` 停步分段转镜 → `10°..55°` 边走边 `contact 1` 追正 → `≤10°` 直走；单指把死区收到 26°（`:851-935`）
5. 记账 `MotionCommand{accounted_dt, true, false /*sprinting*/, move_rel_deg, 1.0, applied_cam_dx}`（`:967`）
6. 跳跃提示兜底（`:978-982`）→ 卡滞先查误触对话（`:988-1008`）→ 再按边累计封边（`:1011-1060`）

### 1.7 降级链（真实存在的三条）

#### 链 ①：**四档建图链 `RebuildTier`**（任务里说的"四档"就是这个）

判定式（`bpp_map_rebuild.cpp:588-593`）：

```cpp
if (visual_ok && cache_ok) return RebuildTier::APlusB;
if (visual_ok)             return RebuildTier::A;
if (cache_ok)              return RebuildTier::B;
                           return RebuildTier::Original;
```

| 档 | 触发 | 基础栅格来源 | `tile_size_px` | 1 tile = ? 米 | 砍树 | 备注 |
| :--- | :--- | :--- | :--- | :--- | :---: | :--- |
| **A+B** | 视觉成功 + BPP 缓存可用 | B 地形 `terrain_model_to_grid_data`（`:2014`），再 `overlay_visual_obstacles(base, visual)`（`:2046`）叠视觉障碍 | pano 陆地 bbox 反算（`bpp_map_rebuild.cpp:2172`） | **0.6 m**（1 格 = 1 世界格） | ✅ | `meta.grid_w/h = 208×144`（`task_nav_actions.cpp:229-230`） |
| **A** | 只有视觉 | 视觉栅格 `det_res.value.grid` | `cfg.tile_size_px` = **32**（`task_nav_actions.cpp:551`） | **未定义**（32 pano px，米数取决于缩放） | ✅ | `grid_w = ceil(pano_w/32)`（`:559`） |
| **B** | 只有 BPP 缓存（视觉失败/退化） | B 地形 | `model.cell_px` = **32**（`bpp_map_rebuild.cpp:2301`） | 逻辑上 0.6 m，但 px↔tile 换算错（§4/A9） | ❌ | `terrain_only=true`，只产出 `grid.bin`+`pano_meta.json`+`bpp_terrain.json` |
| **Original** | 两者都失败 | 保留旧缓存 / 走原有视觉检测 | 沿用旧 meta | — | — | — |

- 档位落盘到 `pano_meta.json` 的 `rebuild_tier` / `terrain_only`（`island_cache.cpp:657-658`, `:728-732`；结构体 `nav_types.hpp:182-190`）。
- 决策点两处：建图 `task_nav_actions.cpp:604`、更新 `:860`（均调 `bpp::resolve_rebuild_tier(true, bpp_probe.available)`）。
- 砍树闸门：`tier_allows_woodcutting(tier) == tier_has_visual(tier)`（`bpp_map_rebuild.cpp:603-605`），terrain-only 的岛屿 `is_degenerate_island_cache` 直接放行（`island_cache.cpp:1160-1163`，注释"B 单独可用：没有 pano/树木是预期状态，可寻路；砍树在 task_woodcutting 显式拒绝"）。
- 现场日志锚点：
  - `"BPP 缓存地形就绪：UID=… poly=… 208x144 beach=… cliff=… grass=… missing=…"`（`task_nav_actions.cpp:184-193`）
  - `"BPP 缓存地形不可用，已降级为 <tier>（视觉重建继续，B 不阻塞建图）：<err>"`（`:203-207`）
  - `"BPP 全景陆地包围盒配准失败，回退全幅线性映射（B 地形仍保留）"`（`:222`）
  - `"视觉重建失败，已降级为 B（terrain_only）：仅产出 grid.bin + bpp_terrain.json，可寻路但禁止砍树"`（`:294-298`）
  - `"B 可用但该岛屿已有 A 视觉缓存，拒绝用 terrain_only 覆盖"`（`:285`）

> **回答"有高程时走什么、没高程时退回什么"**：分叉点不是"高程"，而是"有没有 BPP 缓存地形（B）"。
> 有 B → `elevation` 被算出来但立刻丢弃，A\* 只见 `GridCellKind`；无 B → 连 `elevation` 都不存在。
> 两条路的终点是**同一个只认 5 档格类代价的 A\***，地形差异只体现在"哪些格被标成什么类"。

#### 链 ②：路径规划三档（`NavSession::plan_path_to`）

```
1) 有区域约束且目标在允许区 → plan_path_astar(build_planning_grid(遮罩禁区))     nav_session.cpp:675
2) 失败 → allow_cliff_jump ? plan_path_astar(grid_) : plan_path_astar(禁跳网格)   :678-682
3) 仍失败 → 返回空路径，调用方掉回盲搜（纯视觉寻海等）
```
起点吸附 `nearest_walkable_cell(start, 8, !allow_cliff_jump)`（`:667`），A\* 内部再放宽到 `max(snap_radius,14)`（`route_planner.cpp:89`）。
注释显式承认这条兜底：`:665`「避免 A\* 直接返回空路径把缓存岛图导航整段踢出掉回盲搜兜底！」

#### 链 ③：返海四执行档（`navigate_to_coast`）

| 档 | 触发 | 动作 | 位置 |
| :--- | :--- | :--- | :--- |
| ① Tier 1 直判 | 首帧 `arrived_at_coast()`（纯深海 ≥0.075 等） | 零触控到位 | `coast_navigator.cpp:867-890` |
| ② Tier 1 地平线守卫直走 | `horizon_ratio ≥ 阈值`，压满俯视复检通过 | `guarded_walk_to_ocean` ≤ 2.2s | `:891-919` |
| ③ Tier 2 缓存岛图 | 有可用缓存（必要时先 `ensure_island_map_ready` 自动建图 1 次） | flood-fill → Dijkstra 选岸 → A\* + VO + 纠偏 + 2×跳败封边，见海早停 | `:920-1115` |
| ④ Tier 3 无缓存 M 图 360° | ①②③ 全失败且 `allow_uncached_map_fallback && timeout>=10`，预留 35%（≤28s）预算 | 开图 → 定位 → 外海方位 → 分段守卫行进 + 侧绕脱困 | `:1116-1231`（预算 `:931-933`） |

---

## 2. 速度与尺度参数总表

单位：`tile` = 建图栅格。**关键事实：全仓没有任何代码把 tile 换算成米**（`kWorldGridMetersPerCell` 不进导航数学）。

| 常量 / 字段 | 当前值 | 单位 | 位置 | 与实测是否一致 |
| :--- | ---: | :--- | :--- | :--- |
| `CalibrationData::v_walk` | **1.30** | tiles/s | `nav_types.hpp:305` | ⚠️ 仅对 tier A（32 pano px/tile）自洽；对 A+B/B（0.6 m/tile）差 3.83×，见 §3.1 |
| `CalibrationData::v_sprint` | **1.82** | tiles/s | `nav_types.hpp:306` | ✅ 比例对（1.82/1.30 = 1.400 vs 实测 1.398）；绝对值同 v_walk 偏小 |
| `CalibrationData::v_slow_walk` | **0.75** | tiles/s | `nav_types.hpp:307` | ❌ 对 Ctrl 慢走差 2×（比值 0.577 vs 实测 0.293）；对摇杆内圈 0.77 差 2.7%；**且从未被运动学读取**（§4/A2） |
| `CalibrationData::deg_per_camera_px` | **0.25** | deg / 720p px | `nav_types.hpp:308` | ⚠️ 实测 0.20（5.0 px/deg）/ 0.24（4.17 px/deg），偏高 4%–25% |
| `CalibrationData::arrow_foot_offset_px` | 18.0 | 720p px | `nav_types.hpp:309` | ❓ 无实测依据（§4/C2） |
| `CalibrationData::px_to_tile_vo` | **0.015** | tile / 主画面 px（⇒ 66.7 px/tile） | `nav_types.hpp:310` | ❓ 无实测依据（§4/C1） |
| `kFallbackDegPerCamPx` | 0.25 | deg / 720p px | `nav_session.cpp:30`；`coast_navigator.cpp:27` | ⚠️ 两份重复定义，与 0.24 实测并存 |
| `task_patrol` 钓鱼转屏 `kDegPerPx` | **0.24** | deg / 720p px（注释：实机 4.17 px/deg） | `task_patrol.cpp:633`, `:2582`（`kPxPerDeg=3.55` `:632`） | ✅ 有实测注释，但不复用 calibration |
| 转镜灵敏度（注释/文档） | **~5.0** px/deg（⇒ 0.20 deg/px） | px / deg | `virtual_joystick.cpp:269`；`docs/zh/dev/mobile-asset-and-nav-index.md:161`；`docs/zh/user/calibration-guide.md:83` | 实测值，**代码里没有对应常量** |
| `pier_yaw_align_dx` 默认 `px_per_deg` | **8.0**（⇒ 0.125 deg/px） | px / deg | `coastal_contour.hpp:230` | ❌ 差 1.6–2.0×；仅单测调用，实为死代码 |
| `tile_size_px`（tier A 默认） | **32.0** | pano px / tile | `nav_types.hpp:127`, `:174`；`task_nav_actions.hpp:32`, `:57`；`voxel_detector.cpp:2121` | 与文档「最低缩放 ~40–45 地图 px/s」自洽（40/32=1.25 ≈ 1.30） |
| `tile_size_px`（tier A+B） | pano 陆地 bbox 反算 `0.5·(scale_x+scale_y)` | pano px / **世界格** | `bpp_map_rebuild.cpp:2172`（回落 `:2190`）；写入 `task_nav_actions.cpp:226` | 1 tile ≡ 1 世界格 ≡ 0.6 m |
| `kWorldGridMetersPerCell` | **0.6** | m / 世界格 | `bpp_map_rebuild.hpp:24` | ✅ 与实测"格边长 0.6 m"一致；**只用于 stats 输出**（`bpp_map_rebuild.cpp:2228`） |
| `kWorldGridWidth/Height` | **208 / 144** | 格 | `bpp_map_rebuild.hpp:22-23` | 全域 124.8 m × 86.4 m |
| `kWorldGridOriginGx/Gz` | 416.0 / 208.0 | 世界格 | `bpp_map_rebuild.hpp:25-26` | — |
| `kArrivalRadiusTiles` | 0.85 | tile | `nav_session.cpp:26` | 0.6 m/tile ⇒ 到位容差 0.51 m |
| `kWaypointAdvanceRadiusTiles` | 0.65 | tile | `nav_session.cpp:27` | ⇒ 0.39 m |
| `step_dt` 钳位（主推进） | `[0.12, 0.48]` s | s | `nav_session.cpp:854` | ❌ 与 v_walk=1.30 直接冲突（走 1 格需 0.77s） |
| `step_dt` 钳位（回岸） | `[0.10, 0.25]` s | s | `coast_navigator.cpp:1369` | 另一套，更紧 |
| `step_dt` 钳位（砍树） | `[0.08, 0.32]` s | s | `task_woodcutting.cpp:335` | 第三套 |
| 跳跃 hold + 补时 | `0.05` + `0.16` s | s | `nav_session.cpp:943`, `:946` | 实测全程 0.95 s：**只建模了空中段** |
| 跳跃提示节流 | 0.55 | s | `nav_session.cpp:809` | — |
| 跳跃失败封边阈值 | 2 | 次 | `route_planner.hpp:24` | — |
| `StallDetector`（会话） | `{5, 1.2, 0.15}` | 拍 / s / 位移比 | `nav_session.hpp:334` | 标定用 `{4, 1.0, 0.15}`（`map_sweep_calib.cpp:151`） |
| 摇杆半径 | 152 | 720p px | `virtual_joystick.hpp:24` | ✅ 注释实测：r=96 → 0.77 tiles/s（内圈），r=152 → 1.31 tiles/s（`:22-23`） |
| 标定走速 | `dist_w / max(0.35, el_w)` | tiles/s | `map_sweep_calib.cpp:852`（写入 `:968`） | 与 `v_walk` 同单位 |
| 标定 sprint 比例 | `×1.45` | — | `map_sweep_calib.cpp:863` | ❌ 与默认 1.398 不一致 |
| 标定 slow 比例 | `×0.55`（实测点 `mag=0.45`） | — | `map_sweep_calib.cpp:864`, `:914` | ❌ 与默认 0.577 / 摇杆实测 0.592 都不一致 |
| `sanitize` 回填 sprint | `v_walk × (1.82/1.30)` = 1.400 | — | `pose_estimator.cpp:830` | 第三套比例 |
| `sanitize` 回填 slow | `v_walk × (0.75/1.30)` = 0.577 | — | `pose_estimator.cpp:824` | 第四套比例 |
| 无障碍单指脉宽 | 0.26 | s | `task_patrol.cpp:26`；`task_patrol_pickup.cpp:317` | 决定脉冲式行走的量化步长 |
| `deg_per_camera_px` 合法区 | `[0.08, 0.45]`（5 处）/ 只有下界 0.05、0.08（2 处） | deg/px | §3.2 | ❌ 上下界不一致 |
| `px_to_tile_vo` 合法区 | `(1e-5, 0.25]` | tile/px | `pose_estimator.cpp:841` | ❌ 跨 25000×，等于无防护 |

---

## 3. 与给定实测值的逐条对照

### 3.1 三档地面速度与"尺度三角"

| 实测 | 代码值 | tier A（32 pano px/tile） | tier A+B / B（0.6 m/tile） | 判定 |
| :--- | :--- | :--- | :--- | :--- |
| 慢走 Ctrl **0.875 m/s**（复测 0.857） | `v_slow_walk = 0.75` tiles/s | 0.45 m/s（按 0.6 m/tile） | 同左 | ❌ 差 1.9×；且该字段**没被任何运动学读取**（§4/A2） |
| 正常走 **2.989 m/s**（2.913/2.924） | `v_walk = 1.30` tiles/s | 若 1 tile≈0.6 m ⇒ **0.78 m/s**，差 **3.83×** | 同左 | ❌ 应为 **4.98 tiles/s**（= 2.989/0.6） |
| 跑步 Shift **4.180 m/s**（4.148/4.167） | `v_sprint = 1.82` tiles/s | 比例 1.400 ✅ | 同左 | ❌ 绝对值差 3.83×；比例正确 |

> **关于"差 1.9×"**：`2.989 ÷ 1.30 = 2.30 m/tile`。若 1 tile = 0.6 m（`kWorldGridMetersPerCell`），差值是 **3.83×**；只有 1 tile ≈ 1.15 m 时才是 1.9×。两者不可能同时成立——这正是核心矛盾：**代码同时持有"1 tile = 0.6 m"（A+B/B 档）与"1 tile = 32 pano px，米数未知"（A 档），而 `v_walk` 只按后者标定。**

分歧的可查来源：`docs/zh/dev/mobile-asset-and-nav-index.md:160` 记录「最低缩放地图跑速约 **~40–45 地图 px/s**」。`40/32 = 1.25`、`45/32 = 1.41`，正好覆盖 `v_walk = 1.30`。**即 1.30 的定义是"每 32 pano 像素一个 tile"，不是"每 0.6 米一个 tile"。**

`v_walk` 应与 `tile_size_px`/`rebuild_tier` 联动，而不是一个全局常量：

| 档 | 1 tile | v_walk 应为 | v_sprint | v_slow(Ctrl) |
| :--- | :--- | ---: | ---: | ---: |
| A+B / B | 0.6 m | **4.98** tiles/s | 6.97 | 1.46 |
| A（`tile_size_px=32`，pano 宽 W px，min-zoom 比例 k=px/m） | 32/(k) m | `(2.989·k)/32` | `×1.398` | `×0.293` |

### 3.2 `deg_per_camera_px`：四处并存 + 七处钳位

| # | 值 | 位置 | 性质 |
| ---: | ---: | :--- | :--- |
| 1 | 0.25 | `nav_types.hpp:308` | 未标定默认（无实测出处） |
| 2 | 0.25 | `nav_session.cpp:30`；`coast_navigator.cpp:27` | 零值兜底（**重复定义两份**） |
| 3 | **0.24** | `task_patrol.cpp:633`, `:2582`（注释"实机 ~0.24°/px (4.17 px/°)"） | 钓鱼转屏，**有实测注释** |
| 4 | **0.20** | `virtual_joystick.cpp:269`（注释"~5.0 px/deg"）+ 文档两处 | 实机实测，**只有注释没有常量** |
| 5 | 0.125 | `coastal_contour.hpp:230`（`px_per_deg=8.0`） | 死代码（仅单测） |

钳位点（"三重钳位"实际 **7 处**，上下界不一致）：

| 位置 | 钳位 | 上界 |
| :--- | :--- | :---: |
| `pose_estimator.cpp:838` | `clamp(0.08, 0.45)` | ✅ |
| `pose_estimator.cpp:871`（EMA 后；比例先 `clamp(0.65,1.45)` `:868`） | `clamp(0.08, 0.45)` | ✅ |
| `nav_session.cpp:728` | `clamp(0.08, 0.45)` | ✅ |
| `coast_navigator.cpp:282` | `clamp(0.08, 0.45)` | ✅ |
| `map_sweep_calib.cpp:125`；候选再判 `[0.08,0.45]`（`:959`） | `clamp(0.08, 0.45)` | ✅ |
| `nav_session.cpp:851-852` | `max(0.05, …)` | ❌ **无上界** |
| `task_woodcutting.cpp:79/334/472` | `max(0.08, …)` | ❌ **无上界** |

### 3.3 跳跃与位移

| 实测 | 代码现状 | 判定 |
| :--- | :--- | :--- |
| 空中 **~1.5 m/s 固定，与地面速度无关** | 无任何跳跃速度模型；跳跃期间继续用 `v_walk` 记账（`nav_session.cpp:945-948` 只把 0.16s 加进 `actual_move_dt`） | ❌ 完全未建模 |
| 净抬升 **0.6074 m**，峰值 0.7037 m | 高程分档边界 0.30/1.00/1.50 m（`bpp_map_rebuild.cpp:1915`），且 `elevation` 不进寻路 | ❌ 0.6074 落在 level2 区间中部，无法判定可跳性 |
| 全程 **0.95 s**（0.08/0.12/0.18/0.15/0.09/0.27，剩 0.06 未归类） | `hold 0.05 + sleep 0.16` = 0.21 s（`nav_session.cpp:943-946`） | ❌ 少 0.74 s；起跳前骤停+下蹲(0.20s)、落地后恢复(0.36s)全未计 |
| 格边长 **0.6 m** | `kWorldGridMetersPerCell = 0.6`（`bpp_map_rebuild.hpp:24`），仅输出 | ⚠️ 数值对，链路断 |
| **chunk 16 格** | 全仓无 chunk | ❌ 不存在 |

---

## 4. 不一致清单

### A. 确定性 bug（与实测无关，可直接判定为错）

| # | 问题 | 证据 | 后果 |
| ---: | :--- | :--- | :--- |
| **A1** | **跳边代价单向不对称**：`edge_cost` 只按**目标格**计 `requires_jump` 与 `2.5/3.5` | `route_planner.cpp:233`, `:251-255` | `Walkable→Cliff1` 付 2.5 且标 jump；`Cliff1→Walkable` 只付 1.0 且不标 jump。去/回程代价不等，A\* 会规划"跳上去再从崖上走下来"，而落崖既不扣代价也无动画时间 |
| **A2** | **`v_slow_walk` 是只写字段**：仅出现在 `sanitize`/`save`/`load`/`calib`，运动学只有 `sprinting ? v_sprint : v_walk` | `pose_estimator.cpp:543`；`nav_session.cpp:317`；赋值 `map_sweep_calib.cpp:968-970`、`pose_estimator.cpp:824-827` | 慢走档在寻路执行时完全无效。更糟：它是按 `mag=0.45` 测的（`map_sweep_calib.cpp:914`），若直接接到 `speed*mag*dt`（`pose_estimator.cpp:545`）会**二次乘 0.45** |
| **A3** | **`deg_per_camera_px` 钳位不一致**：5 处 `[0.08,0.45]`，2 处只有下界 | `nav_session.cpp:851-852`；`task_woodcutting.cpp:79/334/472` vs `pose_estimator.cpp:838` | 同一会话两套换算：`sanitize` 把 0.9 压到 0.45，`step_along_path` 仍按 0.9 算 → 转镜量 2× 偏差、朝向发散 |
| **A4** | **sprint/slow 比例有 4 套**：默认 1.398/0.577；自动标定 1.45/0.55；`sanitize` 回填 1.400/0.577；摇杆实测 0.592 | `nav_types.hpp:306-307`；`map_sweep_calib.cpp:863-864`；`pose_estimator.cpp:824-830`；`virtual_joystick.hpp:22-23` | 标定一次后 sprint 从 1.398 变 1.45（+3.7%）、slow 从 0.577 变 0.55（−4.7%）；测试也写了两套（`test_v6_nav_pose_session.cpp:1018` 用 `×1.5`） |
| **A5** | **`step_dt` 上限 0.48 s 与 `v_walk` 互锁** | `nav_session.cpp:854`；另两套在 `coast_navigator.cpp:1369`、`task_woodcutting.cpp:335` | `v_walk=1.30` 时走 1 格需 0.77 s，被判成 0.48 s ⇒ 每拍**少推 38%**，位姿只记 0.62 格。这制造了 `nav_session.cpp:825` 自己承认的「小地图与实际步速的 1.5~2x 滞后」 |
| **A6** | **`1295/735` = 1280×720 + 15px 硬编码** | `island_cache.cpp:1178` | 1080p/2K 采集的残图会被当合法缓存接受；720p 但真无树的岛图会被误杀。terrain-only 已单独放行（`:1160`），非 terrain-only 仍受影响 |
| **A7** | **`pier_yaw_align_dx` 的 `px_per_deg=8.0`**（0.125 deg/px） | `coastal_contour.hpp:230`；`coastal_contour.cpp:1184` | 与实测 0.20/0.24 差 1.6–2.0×。当前只单测调用，接回即 2× 转角误差 |
| **A8** | **`kFallbackDegPerCamPx` 两份同值常量** | `nav_session.cpp:30`；`coast_navigator.cpp:27` | 改一处不改另一处即静默分歧 |
| **A9** | **tier B（terrain_only）把 208×144 世界格栅格配上 `tile_size_px = 32`** | `bpp_map_rebuild.cpp:2301`（`meta.tile_size_px = model.cell_px`），`:2302`（`grid_w = cols = 208`），`:2306`（`pano_w = 0`） | 无 pano 时 `project_map_hit_to_pano_px` 直通屏幕像素，`meta.px_to_tile(foot_px)` 仍除 32 ⇒ 1280×720 下最多只能映射到 tile (40,22)，**玩家被钉在栅格西北角**；`plan_directed_map_swipes` 会按 `208×32 = 6656 px` 的假想 pano 计算拖拽（`pose_estimator.cpp:747-750`），永远够不到预测点。B 档"可寻路"实际不可用 |

### B. 疑似尺度混用（同一物理量在不同层用了不同"米/tile"）

| # | 问题 | 证据 | 量化 |
| ---: | :--- | :--- | :--- |
| **B1** | **`v_walk` 单位是"32 pano px/tile"，但 A+B/B 档的 tile 是 0.6 m 世界格** | `nav_types.hpp:305` vs `bpp_map_rebuild.hpp:24`；换算链在 `bpp_map_rebuild.cpp:2014-2044` 断掉（不读 `tile_size_px`/米数） | A+B 下 1.30 tiles/s = 0.78 m/s（应 4.98）；差 3.83× |
| **B2** | **`tile_size_px` 在档位间语义不同**：A 恒 `32.0` 常量，A+B 由陆地 bbox 反算（可能 6–20 px），B 错写 32 | `task_nav_actions.cpp:551` vs `:226`；`bpp_map_rebuild.cpp:2301` | 同一岛 A / A+B 的格数可差 208/40 ≈ **5.2×**，而 `v_walk`、`kArrivalRadiusTiles`、`step_dt` 全按 tile 计 |
| **B3** | **`px_to_tile_vo` 假设"主画面像素→tile"是常数**，但主画面是俯斜第三人称，px/米随距离、俯仰、FOV 变化，且与 `tile_size_px` 无任何联动 | `nav_types.hpp:310`；`pose_estimator.cpp:603-604` | 0.015 ⇒ 66.7 px/tile。若实际 278 px/tile（任务描述中的 4.2×），VO 位移高估 4.2×，`w_vo ≤ 0.85`（`pose_estimator.cpp:596`）只压住一部分 |
| **B4** | **转镜灵敏度四套并存**（0.20/0.24/0.25/0.125）且都叫 "deg per px" | §3.2 | 同一次 180 px 拖拽：36° / 43.2° / 45° / 22.5° |
| **B5** | **`kWorldGridMetersPerCell` 只进 stats，不进导航** | `bpp_map_rebuild.cpp:2228` | 0.6 m 这个唯一标定锚对寻路零贡献 |
| **B6** | **`elevation` 分档 0.30/1.00/1.50 m 与跳跃能力 0.6074 m 不匹配** | `bpp_map_rebuild.cpp:1915` vs 实测 | level2（0.30–1.00 m）跨过可跳边界；字段还被丢弃（`:2014-2044`） |
| **B7** | **`ShallowWater → NarrowRiver`（可跳）不看水深/落差** | `bpp_map_rebuild.cpp:2034-2035` | 浅水一律等价"3.5 + 需跳跃"，宽浅滩也会被当可跳窄河 |

### C. 缺实测依据（数值存在但无可复核来源）

| # | 参数 | 位置 | 缺什么 |
| ---: | :--- | :--- | :--- |
| **C1** | `px_to_tile_vo = 0.015` | `nav_types.hpp:310` | 无任何注释/文档/测试给出"多少主画面 px 对应 1 tile"。`test_v3_nav.cpp:678` 只是用同一常量反算，非独立校验；`sanitize` 合法区 `(1e-5, 0.25]` 跨 25000×，无防护意义 |
| **C2** | `arrow_foot_offset_px = 18.0` | `nav_types.hpp:309` | 无实测记录。它以 720p 常量直接加到箭头质心（`player_locator.cpp:578-579`），是所有位移测量的系统偏置源 |
| **C3** | `v_slow_walk = 0.75` | `nav_types.hpp:307` | 注释称"摇杆内圈档"，但 `virtual_joystick.hpp:22` 实测是 **0.77**（差 2.7%）；且无时序验证 |
| **C4** | `Cliff1=2.5` / `NarrowRiver=3.5` | `nav_types.hpp:102`, `:104` | 无文档说明是"几何绕行等价长度"还是"时间折算"；实测跳跃 0.95 s 从未参与 |
| **C5** | `deg_per_camera_px = 0.25` 默认 | `nav_types.hpp:308` | 三处实测指向 0.20–0.24，0.25 无出处 |
| **C6** | `game_cache_cell_px = 32` / `model.cell_px` | `task_nav_actions.hpp:45`；`bpp_map_rebuild.cpp:2018` | 与 `kWorldGridMetersPerCell=0.6` 只靠"1 格=1 格"关联，无分辨率依据；且被误当作 px/tile 写入 terrain-only meta（A9） |
| **C7** | `kArrivalRadiusTiles=0.85` / `kWaypointAdvanceRadiusTiles=0.65` | `nav_session.cpp:26-27` | 无实测（多少米算"到了"、路点提前量多大） |

---

## 5. 可执行的修正建议

### 5.1 可以直接改（无需新实测）

| 优先级 | 动作 | 具体改法 | 回归 |
| :--- | :--- | :--- | :--- |
| **P0** | 让 `v_walk` 尺度显式化 | 在 `CalibrationData` 增 `v_walk_m_s = 2.989`，运行期用 `tiles_per_s = v_walk_m_s / meters_per_tile(meta)`；`meters_per_tile` 按档位返回：A+B/B → 0.6，A → `tile_size_px / min_zoom_px_per_m`（后者先按 C1/M1 实测填） | `test_v6_nav_pose_session` 全部速度用例 |
| **P0** | 修 A1 跳边不对称 | `edge_cost` 取 `src_jump = requires_jump(x0,y0)`，返回 `(dst_jump || src_jump) ? std::max(dst_cost, cell_base_cost(Cliff1)) : dst_cost`；`out_jump` 保持 `dst_jump` | `test_v3_nav` / `test_v6_nav_upgrade`（`:582-620` 有现成平路/跳崖用例） |
| **P0** | 修 A9 terrain-only 的 px↔tile | `save_terrain_only_island`（`bpp_map_rebuild.cpp:2288`）不要写 `tile_size_px = cell_px`；改为 `tile_size_px = 0`（或写真实 min-zoom px/格），并在 `reprobe_player_on_map` / `plan_directed_map_swipes`（`pose_estimator.cpp:745` 的 `pano_w` 回退）前，对 `pano_w==0 && terrain_only` 走"无 pano 直通 + 单帧全图可见"分支 | 新增一个 terrain-only 的 attach/reprobe 单测 |
| **P0** | 统一 `deg_per_camera_px` 钳位 | 把 `nav_session.cpp:851-852`、`task_woodcutting.cpp:79/334/472` 改成 `clamp(…, 0.08, 0.45)`；`kFallbackDegPerCamPx` 收敛到 `nav_types.hpp` 单一常量 | 纯一致性，无需回归 |
| **P1** | 统一 sprint/slow 回填比例 | `map_sweep_calib.cpp:863-864` 的 `1.45`/`0.55` 换成与 `pose_estimator.cpp:824-830` 同源的 `constexpr kSprintRatio = 1.82/1.30`、`kSlowRatio = 0.75/1.30` | 单测已断言默认值，改动会暴露不一致 |
| **P1** | 放开 `step_dt` 上限 | `nav_session.cpp:854` 上界 `0.48` → `1.2`；`coast_navigator.cpp:1369` 的 `0.25` → `0.6`；`task_woodcutting.cpp:335` 的 `0.32` → `0.8` | `test_v6_nav_pose_session` 的 stall/arrival 用例 |
| **P1** | 删 `pier_yaw_align_dx` 的 `8.0` 默认值 | 改必填或删函数（仅 `test_v6_coastal_social.cpp:1024-1029` 使用） | 删对应单测 |
| **P2** | `v_slow_walk` 接线或明示废弃 | 若不做慢走：`[[deprecated]]` + 删 `map_sweep_calib.cpp:908-930` 的测量段；若要做：语义改为"`mag=1` 等效速度"（`v_sl_meas / 0.45`），否则 `speed*mag` 二次缩放 | calibration.json 兼容性 |
| **P2** | `is_degenerate_island_cache` 去 720p 硬编码 | 由调用方传入实际视口 `view_w/view_h`，判据改 `pano_w <= view_w + 15 && pano_h <= view_h + 15` | `test_v3_nav` / `test_v6_nav_pose_session` 残图用例 |

### 5.2 必须先实测（否则只是换一组猜测）

| 优先级 | 待测项 | 测法 | 为什么不能猜 |
| :--- | :--- | :--- | :--- |
| **M1** | **`meters_per_tile`**（真实一张岛图里 1 tile = 多少米） | 建图成功后用 M 图箭头跑一条 ≥2 s 直道取 `dist_tiles`，同时用已知地标量米数 → `m/tile`；**A / A+B / B 三档各测一次** | 这是 `v_walk` 一切换算的分母。当前 `1.30 tiles/s` 只在"tile = 32 pano px"定义下自洽，与 `0.6 m/格` 无法同时成立 |
| **M2** | **`px_to_tile_vo`** | 站定录两帧，读 VO `dx_px`，同时用 M 图闭环取真实 tile 位移 → 比值；近/远、正俯/斜俯各 3 组 | 现完全无据，合法区跨 25000× |
| **M3** | **`deg_per_camera_px`** | 单向拖 180 px，用 M 图箭头 `yaw_deg` 差反算（`map_sweep_calib.cpp:936-970` 已有实现），核对是否落在 0.20–0.24 | 三值并存，自动标定候选区 `[0.08,0.45]` 容不下 2× 误差 |
| **M4** | **跳跃时间剖面接入执行层** | 用给定八阶段（0.08/0.12/0.18/0.15/0.09/0.27）建 `JumpTimeline`；起跳前后不再计入地面 `v_walk` | 现在把 0.16 s 睡觉当成全部跳跃开销，等于把 0.95 s 的位移都当"走" |
| **M5** | **高程→可跳性** | 用 `TerrainModel::elevation` 的**连续高度**判 `Δh ≤ 0.60 m` 才允许 `Cliff1`，而不是 0.30/1.00/1.50 分档 | 分档粒度（0.70 m）比可跳高度（0.6074 m）还粗 |
| **M6** | **`arrow_foot_offset_px`** | 同位置改箭头渲染尺寸/缩放，看 `foot_px` 是否随 `area` 线性变化；对比 `-1`（自适应 `0.330·√area`）分支 | 18 px 是全局位移偏置，错了会污染所有速度标定 |

---

## 6. 复核命令（全部只读）

```powershell
# 前提证伪 / 证实
git grep -n "高程"                                  # 零命中
git grep -n "跳边"                                  # 零命中
git grep -n "v_walk_px_s"                            # 零命中
Select-String -Path agent\include\petit\nav\bpp_map_rebuild.hpp -Pattern "RebuildTier"   # 四档在这里（untracked，git grep 搜不到）

# A* 代价与跳边
git grep -n "cell_base_cost\|requires_jump\|kSqrt2" -- agent/src/nav agent/include/petit/nav
git grep -n "soft_cost\|pinched" -- agent/src/nav/route_planner.cpp

# 速度与转角常量
git grep -n "v_walk\|v_sprint\|v_slow_walk\|deg_per_camera_px\|px_to_tile_vo" -- agent

# 尺度
git grep -n "kWorldGridMetersPerCell\|tile_size_px" -- agent
Select-String -Path agent\src\nav\bpp_map_rebuild.cpp -Pattern "meters_per_cell","level\[idx\]","model.elevation","terrain_model_to_grid_data"
git grep -n "1295\|735" -- agent/src/nav

# 每档降级锚点
Select-String -Path agent\src\nav\task_nav_actions.cpp -Pattern "降级为","terrain_only","rebuild_tier"
git grep -n "盲搜兜底\|平滑降级至兜底寻路" -- agent
```

---

## 7. 一句话总结

寻路是一条**纯二维、无高程、无分块、无时间维度**的加权 A\*（`1.0/1.0/2.5/3.5/∞` 五档 + 软缓冲 + 会话封边），外加一条 Dijkstra 选岸、一份 4 邻域平路 A\* 和一份 NN+2-opt TSP；**A\* 本身没有致命缺陷，真正的缺陷全在"速度与尺度"这一层**——`CalibrationData` 用"32 pano px = 1 tile"标定出的 1.30 tiles/s，在 A+B/B 档被当成"0.6 m 世界格"使用（应为 4.98 tiles/s，差 3.83×），中间那步换算（`kWorldGridMetersPerCell`）只写进了 JSON；为了掩盖速度偏小，`step_dt` 被夹在上限 0.48 s，把"速度估计偏慢"固化成"每拍恒定少走 38%"。实测的 `2.989 / 4.180 / 0.875 m/s`、跳跃 0.6074 m / 0.95 s 在代码里**只以注释形式存在**，没有一条进入运行时模型。
