package com.aliothmoon.maafw;

import android.os.ParcelFileDescriptor;
import android.view.Surface;
import com.aliothmoon.maafw.ITouchEventCallback;
import com.aliothmoon.maafw.IMaaRunnerCallback;
import com.aliothmoon.maafw.ITextInputSink;

/**
 * 特权进程的服务面（docs/privileged-runtime.md §6）
 *
 * transaction id 必须显式写死且只增不改：app 升级后旧特权进程可能仍存活，
 * 双方按 transaction code 通信，改动方法顺序会错位
 * destroy() 的 16777114 是 Shizuku user service 的保留 id
 */
interface RemoteService {

    oneway void destroy() = 16777114;

    // ── 生命周期 ──
    void exit() = 1;

    String version() = 2;

    int pid() = 3;

    /** app 侧上报自己的 pid，特权进程据此做 /proc 看门狗，app 消失即自杀 */
    oneway void heartbeat(int appPid) = 4;

    /**
     * piRoot 是解包后的 PI 根目录绝对路径
     * logDir 交给 MaaFramework 落 maa.log 与 Screencap 动作的产物；不设时它按进程 CWD 算，特权进程的 CWD 不可写
     */
    boolean setup(String piRoot, String logDir, boolean isDebug) = 5;

    // ── 显示 ──
    boolean setVirtualDisplayMode(int mode) = 10;

    void setVirtualDisplayResolution(int width, int height, int dpi) = 11;

    /** 返回 display id，失败返回 -1 */
    int startVirtualDisplay() = 12;

    void stopVirtualDisplay() = 13;

    boolean isAppOnVirtualDisplay(String packageName) = 14;

    boolean moveAppToVirtualDisplay(String packageName) = 15;

    oneway void setForceFullscreenOnVirtualDisplay(boolean enabled) = 16;

    oneway void setDisplayPower(boolean on) = 17;

    /**
     * 强改**主屏**分辨率；前台模式要求主屏是 16:9，这是唯一的改法
     * 与 setVirtualDisplayResolution 不是一回事：那个改的是后台虚拟屏，改完只影响虚拟屏上的应用
     */
    boolean setForcedDisplaySize(int width, int height) = 18;

    /** 撤掉 setForcedDisplaySize，主屏回到出厂分辨率 */
    boolean clearForcedDisplaySize() = 19;

    // ── 预览 ──
    // 主线程不等远端，同一 binder 上的 oneway 按序送达；后补的 oneway，旧进程多写的 reply 被丢弃，线格式兼容
    oneway void setMonitorSurface(in Surface surface) = 20;

    oneway void setTouchCallback(ITouchEventCallback callback) = 21;

    // ── 预览上的手动操作 ──

    /**
     * contact 是 0..15 的手指槽位，与 MotionEvent 的 pointer id 同义
     * 单指版本占的 30..32 作废不复用：同 id 换签名会让挺过升级的旧进程拿两个 int 解三个 int
     */
    oneway void touchDown(int x, int y, int contact) = 33;

    oneway void touchMove(int x, int y, int contact) = 34;

    oneway void touchUp(int x, int y, int contact) = 35;

    // ── 代授权限 ──

    /**
     * 用特权身份给 app 自己授权，省掉用户逐个点系统页
     *
     * permissions 与返回值都是 PrivilegedGrant 的位掩码，返回实际授到的那些
     * 用位掩码而不是 Parcelable：Parcelable 的线格式跟着 Kotlin 类布局走，
     * app 升级但旧特权进程仍存活时会解不出来（同本文件开头的 transaction id 约定）
     */
    int grantPermissions(String packageName, int uid, int permissions) = 41;

    // ── 目标应用 ──
    boolean isPackageInstalled(String packageName) = 40;

    // ── 执行 ──
    oneway void setRunnerCallback(IMaaRunnerCallback callback) = 50;

    /** payload 是 RunPlanPayload 的 JSON；立即返回是否受理，进度与结果走回调 */
    boolean startRun(String runPlanJson) = 51;

    /** 幂等；未在跑时也返回 true */
    boolean stopRun() = 52;

    boolean isRunning() = 53;

    /** MaaFramework 版本；未加载返回 null */
    String maaVersion() = 54;

    /**
     * MaaGlobalOption_SaveOnError：节点出错时把现场截图落到 logDir/on_error
     * app 每轮 setup 后现读设置再调；框架核心默认 false，不设就永远不存
     */
    boolean setSaveOnError(boolean enabled) = 55;

    /** 看门狗状态：0=IDLE / 1=WATCHING / 2=APP_DIED（目标 app 是否仍在虚拟屏上） */
    int watchdogState() = 60;

    /** 看门狗当下盯着的包名；没有目标时为空串。运行日志要把它写进那句提示里 */
    String watchdogTargetPackage() = 61;

    // ── 亮屏与解锁 ──

    /**
     * 亮屏并解除锁屏；credential 是纯数字 PIN，无凭证锁屏传空串
     * 返回值见 WakeUnlockResult。整段在特权进程内同步完成——息屏后 app 侧协程会被挂起
     */
    int unlock(String credential) = 70;

    /** 设置页自测：先上锁息屏再解一次 */
    int testUnlock(String credential) = 71;

    /** 上锁并息屏；跑完自动熄屏用它 */
    int lockAndSleep() = 72;

    /**
     * 强停虚拟屏上的目标应用；包名取自看门狗运行期反推的那个
     * 放在特权侧而不是让 app 传包名：外壳不维护包名表，运行期只有这边知道
     */
    boolean stopTargetApp() = 73;

    /** 屏幕当前是否亮着；采「本轮开始时手机是不是醒着」用它 */
    boolean isScreenOn() = 74;

    /**
     * 把 controller 的缓存截图落到 [path]，供 focus 模板的 {image} 用
     *
     * 走文件不回传字节：一张 720p PNG 几百 KB，binder 事务缓冲总共才 1MB
     */
    boolean saveCachedImage(String path) = 75;

    /** 把虚拟屏帧缓冲的当前画面存成 PNG 到 [path]；不经 controller，没在跑任务也能截，帧缓冲为空返回 false */
    boolean saveDisplayFrame(String path) = 85;

    // ── 诊断 ──

    /** 任意包的进程退出记录（跨包要 DUMP，shell 自带），JSON 数组，元素是 ProcessExitRecord */
    String getProcessExitRecords(String packageName, long sinceMs, int maxNum) = 86;

    /** 替被杀的上一个特权进程翻系统日志：只留提到它 pid 或进程名前缀的行 */
    String dumpSystemLog(long sinceMs, long untilMs, int pid, String processPrefix) = 87;

    /** 后台虚拟屏的 flag 档位，0 为完整权限，大于 0 是兼容档，没建屏返回 -1 */
    int getVirtualDisplayFlagTier() = 88;

    /** 显示调用卡死时取线程栈：只留在处理 binder 调用或等锁的线程，带 native 采集收尾停在哪一步；不能加锁 */
    String dumpThreads() = 89;

    /** 同 setDisplayPower，但等做完并回结果：17 号是 oneway，改不了签名 */
    boolean setDisplayPowerSync(boolean on) = 90;

    /**
     * 最近一次唤醒解锁（含自测）的步骤与耗时，不含 PIN 与轨迹
     * sinceElapsedMs 为 App 发起解锁时的 elapsedRealtime，更早开始的返回空串
     */
    String getLastWakeTrace(long sinceElapsedMs) = 91;

    /** 指定屏上可见任务的包名，供定时的应用黑名单判定；判不出返回 null */
    List<String> getVisiblePackages(int displayId) = 92;

    /** 当前帧编码成 JPEG 直接回传（长边缩到 1280）；无帧或失败返回 null。完成推送附图用 */
    byte[] captureFrameJpeg(int quality) = 93;

    /** 后台虚拟屏上的目标游戏帧率；未监控返回 -1 */
    float getGameFps() = 76;
    /** app 每轮开始前注册；InputText 里按键打不出来的文本经它交给无障碍写入 */
    oneway void setTextInputSink(ITextInputSink sink) = 77;

    // ── 解锁手势（docs/scheduled-triggers.md）──
    // 录制整段在特权进程里跑：要锁屏、读 /dev/input 原始触摸，app 侧那时多半已被挂起

    /** 开始录制：锁屏息屏 → 亮屏 → 等用户解锁一次；立即返回，结果靠轮询取 */
    oneway void startGestureRecord(int timeoutMs) = 78;

    /** 录制状态快照，GestureRecordResult 的 JSON；终态被读走一次后回到 IDLE */
    String pollGestureRecord() = 79;

    oneway void cancelGestureRecord() = 80;

    /** 按录好的手势解锁；gestureJson 是 UnlockGesture 的 JSON */
    int unlockWithGesture(String gestureJson) = 81;

    /** 设置页自测：先上锁息屏再按手势解一次 */
    int testUnlockGesture(String gestureJson) = 82;

    // ── 系统显示设置 ──

    /** 荣耀「智能分辨率」是否开着（global low_resolution_switch）；开着时后台模式识别会出错 */
    boolean isSmartResolutionEnabled() = 83;

    // ── 运行通知 ──

    /**
     * 断开 / 恢复某个包的联网；只认 com.xiaomi.xmsf，别的包一律拒绝
     *
     * 超级岛的云端鉴权断网即放行，运行通知选「超级岛」时在进度通知期间断开它
     */
    boolean setPackageNetworkingEnabled(String packageName, boolean enabled) = 84;

    // ── MCP 虚拟屏与受限调试控制（94..104，严格只增不改） ──

    /** 当前活跃后台虚拟屏 displayId；未创建返回 -1（绝不返回 0） */
    int getVirtualDisplayId() = 94;

    /** 虚拟屏状态 JSON: {"displayId":int,"width":int,"height":int,"dpi":int,"flagTier":int,"mode":int} */
    String getVirtualDisplayInfo() = 95;

    /** 仅在虚拟屏（displayId > 0）上拉起/切回目标应用；未建虚拟屏返回 false */
    boolean launchAppOnVirtualDisplay(String packageName, boolean forceStop) = 96;

    /** 强制停止指定包名（仅限虚拟屏控制白名单包名如 com.miHoYo.Planet） */
    boolean stopPackage(String packageName) = 97;

    /** 在虚拟屏上执行同步点击/长按，try/finally 保证抬手；displayId <= 0 返回 false */
    boolean tapVirtualDisplay(int x, int y, int durationMs, int contact) = 98;

    /** 强制取消虚拟屏上所有活跃触摸槽位（防卡键/卡摇杆） */
    boolean cancelTouches() = 99;

    /** 经 TextInputDispatcher 向虚拟屏当前目标窗口输入文本 */
    boolean inputTextOnVirtualDisplay(String text) = 100;

    /** 将虚拟屏当前帧直接编码为 JPEG 落盘到 path（App 外部私有目录），规避 Binder 1MB 事务上限 */
    boolean saveDisplayFrameJpeg(String path, int quality) = 101;

    /** 在虚拟屏上执行同步插值滑动（steps >= 1，try/finally 保证抬手） */
    boolean swipeVirtualDisplay(int x1, int y1, int x2, int y2, int durationMs, int steps, int contact) = 102;

    /** 蓄力按住并截帧：DOWN -> 可选 MOVE -> sleep(holdMs) -> saveDisplayFrame(framePath) -> 可选 UP（try/finally 兜底） */
    boolean holdAndSaveDisplayFrame(int x, int y, int moveToX, int moveToY, int holdMs, String framePath, boolean releaseAfter, int contact) = 103;

    /** 受限双指捏合手势（contact 0/1，durationMs <= 2000，try/finally 双指抬手） */
    boolean pinchVirtualDisplay(int cx, int cy, int startRadius, int endRadius, int durationMs, int steps) = 104;

    // ── S0.5 结构化诊断与权威运行结果（105..107，严格只增不改） ──

    /** 返回最近一次 setup 的脱敏结构化诊断 JSON（SetupDiagnosisReport）；未执行或旧远端不支持时返回空串 */
    String getLastSetupDiagnosis() = 105;

    /** 返回标准 display.json（schemaVersion=1）结构化诊断快照；未观测字段为 null 并附 unknownReason */
    String getDisplayDiagnosticsJson(String executionId, String targetPackage) = 106;

    /** 按 executionId 同步查询权威运行终态与逐任务业务结果 JSON（RunSummaryWire），兜底 oneway 回调丢失 */
    String getLastRunResultJson(String executionId) = 107;

    // ── 客户端死亡令牌监控（108，严格只增不改） ──

    /** 注册客户端主进程 Binder 令牌，挂接 DeathRecipient 实现主进程异常死亡毫秒级自毁清理 */
    void registerClientDeathToken(IBinder token) = 108;

    // ── 业务/配置熔断停机（109，严格只增不改） ──

    /** 因系统或配置硬拒收熔断停机，锁定 BUSINESS_FAILURE 与首因错误码，绝不误记为 USER_CANCEL */
    boolean stopRunWithFailure(String errorCode, String reason) = 109;

    // ── 受控 PI 隔离镜像兜底（110..111，严格只增不改） ──

    /**
     * 若特权侧受控镜像（/data/local/tmp/maafw-pi/<pkg>/pi）已完整落盘且指纹匹配，直接返回镜像根路径（0 拷贝复用）；
     * 不匹配或不可用返回空串。仅在 REMOTE_ONLY_PI_UNAVAILABLE 场景下按需调用。
     */
    String getStagedPiRootIfMatches(String fingerprint) = 110;

    /**
     * 通过 Binder 管道流式接收主应用打包的 PI 无压缩归档并安全解包至受控镜像目录，
     * 校验入口文件后原子替换生效目录并写入指纹；成功返回生效镜像根路径，失败清理暂存并返回空串。
     */
    String stagePiFromPipe(in ParcelFileDescriptor readFd, String fingerprint) = 111;

    // ── 前台热迁移（112，严格只增不改） ──

    /**
     * 将后台虚拟屏中存活的目标应用安全热迁回物理主屏（Display #0），校验落位后再销毁空虚拟屏并切回 PRIMARY 模式；
     * 迁回失败时兜底销毁虚拟屏并在主屏冷启动，避免 VD_DESTROY_CONTENT 误杀或被虚拟屏旧 SingleTask 吞启动。
     */
    boolean migrateAppToPrimaryDisplay(String packageName) = 112;

    // ── 蓄力按住截帧拖拽前静止时长参数化（113，严格只增不改） ──

    /**
     * 蓄力按住并截帧（支持参数化拖拽前静止时长）：
     * DOWN -> 若存在位移先静止 sleep(holdBeforeDragMs)（默认 260ms 越过 250ms 抛竿蓄力门槛防误滑屏转镜）
     * -> 平滑 MOVE -> sleep(holdMs) -> saveDisplayFrame(framePath) -> 可选 UP（try/finally 兜底）。
     */
    boolean holdAndSaveDisplayFrameWithPreDrag(int x, int y, int moveToX, int moveToY, int holdBeforeDragMs, int holdMs, String framePath, boolean releaseAfter, int contact) = 113;

    // ── 虚拟屏触控原地自愈（114，严格只增不改） ──

    /**
     * 对活跃后台虚拟屏执行 L1~L3 原地输入恢复（槽位清洗 -> 焦点与输入事务重同步 -> 可选非粘性探针），
     * 严禁原地重建虚拟屏或触碰物理主屏 Display #0；返回脱敏结构化诊断 JSON。
     */
    String recoverVirtualDisplayInputInPlace(int displayId, String reason) = 114;

    // ── 内置预览稳帧、光流补帧与 P0 观测控制（115..122，严格只增不改，禁 Parcelable） ──

    /** 设置内置预览平滑模式：0=原画直通(默认), 1=真帧稳帧, 2=透明拷贝校验, 3=光流补帧60FPS */
    void setPreviewSmoothnessMode(int mode) = 115;

    /** 同步当前显示设备的真实刷新率（Hz），供 VSync 与真帧/补帧节拍器使用 */
    oneway void setPreviewDisplayRefreshRateHz(float refreshHz) = 116;

    /** 通知原生预览渲染器当前是否处于手动触控抢占态（DOWN 立即 0ms 降回原画直通） */
    oneway void notifyPreviewTouchActive(boolean active) = 117;

    /** 同步温控降级、PiP/隐藏及卡帧守卫阻断状态，用于运行期自动安全联防 */
    oneway void setPreviewGuardState(boolean thermalThrottle, boolean thermalCritical, boolean pipOrHidden, boolean staleGuardBlocked) = 118;

    /** 开发者模式：启停 P0 预览帧时序遥测（默认关闭，关闭态 0 分配） */
    void setPreviewTelemetryDebugEnabled(boolean enabled) = 119;

    /** 开发者模式：导出 P0 预览帧时序遥测汇总 JSON（供 preview_quality_validator.py analyze-p0 使用） */
    String exportPreviewTelemetrySummaryJson() = 120;

    /** 开发者模式：重置 P0 预览帧时序遥测缓冲与计数器 */
    void resetPreviewTelemetry() = 121;

    /** 查询特权进程当前生效的预览模式、降级原因与底层能力 JSON（用于诚实双态 FPS 角标） */
    String getPreviewStatusJson() = 122;

    // ── 内存压力联动释放（123，严格只增不改） ──

    /**
     * 透传主进程收到的 ComponentCallbacks2.onTrimMemory 级别至特权进程；
     * 仅在空闲时按分级释放 ORT 会话 / controller / resource，运行中严格忽略不中断任务。
     */
    oneway void trimMemory(int level) = 123;

    // ── 主屏保活与强停回查（124..125，严格只增不改） ──

    /** App 侧正通过软件屏保 FLAG_KEEP_SCREEN_ON 保持主屏常亮，供 HyperOS 防变暗保活 */
    oneway void setPrimaryScreenKeepOn(boolean enabled) = 124;

    /** 距本进程上次强停该包多少毫秒；没停过或停完又拉起来了返回 -1 */
    long millisSinceForceStop(String packageName) = 125;

    // ── Android 14+ VDM 后台虚拟屏后端（126，严格只增不改） ──

    /** 切换后台虚拟屏后端（VirtualDisplayBackendMode.LEGACY / VDM）；已有活跃虚拟屏时拒绝返回 false */
    boolean setVirtualDisplayBackend(int mode) = 126;

    // ── 虚拟屏状态快照、PiP 预览限频与空闲保活（127..129，严格只增不改） ──

    /** 后台虚拟屏状态快照，VirtualDisplayStatus 的 JSON（含 displayId / usingVdm / flagTier / displayGroupId / hasOwnFocus） */
    String getVirtualDisplayStatusJson() = 127;

    /** 预览渲染最小帧间隔（ms）；画中画小窗限频到 20 FPS（50ms），默认 16ms */
    oneway void setPreviewMinIntervalMs(int intervalMs) = 128;

    /** App 在前台时置 true：预览停投期间仍给空闲虚拟屏续命，Android 14 / 15 上睡了叫不醒 */
    oneway void setPreviewHeld(boolean held) = 129;

    // ── 任务结束可选自动关机（130，严格只增不改） ──

    /** 经特权进程 PowerManager 执行设备关机（仅用户显式启用并在倒计时未被取消后调用） */
    boolean shutdown() = 130;

    // ── 虚拟屏触控与帧健康运行期环形事件尾段（131，严格只增不改） ──

    /** 返回特权进程内有界环形缓冲中记录的触控丢弃/帧恢复事件 JSONL（纯 ASCII、零敏感字段） */
    String getDisplayInputDiagEventsJsonl() = 131;

    // ── 触控恢复诊断、严格在屏判定与受控 L4 应用重启（132..134，严格只增不改，零 Parcelable） ──

    /** 返回 L1~L4 触控恢复、直注入故障与最近一次启动首帧耗时的紧凑诊断 JSON（永不为 null，无数据返回 "{}"） */
    String getInputRecoveryDiagnosticsJson() = 132;

    /** 严格核验目标应用是否运行在当前有效后台虚拟屏（displayId > 0 且运行屏号精确匹配，null 绝不宽松放行） */
    boolean isAppStrictlyOnVirtualDisplay(String packageName) = 133;

    /**
     * 仅允许在后台虚拟屏（displayId > 0）执行的 L4 受控目标应用重启（按需重建虚拟屏）；
     * 主屏一律拒拦返回 PRIMARY_DISPLAY_FORBIDDEN JSON。
     */
    String relaunchTargetAppForRecovery(String packageName, boolean recreateVd, String reason) = 134;
}
