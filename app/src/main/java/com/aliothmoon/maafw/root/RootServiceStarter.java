package com.aliothmoon.maafw.root;

import android.os.Binder;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;

import com.aliothmoon.maafw.RemoteService;
import com.aliothmoon.maafw.remote.internal.PrivilegedCoroutineGuard;
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager;
import com.aliothmoon.maafw.third.Ln;

import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor;

public final class RootServiceStarter {

    private static final String TAG = "RootServiceStarter";
    private static final int DESTROY_TRANSACTION_CODE = 16777115;

    // linkToDeath 随 BinderProxy 被 GC 而失效，须持强引用保证死亡通知可送达
    private static IBinder appLifecycleBinder;
    private static IBinder.DeathRecipient appDeathRecipient;

    private RootServiceStarter() {
    }

    public static void main(String[] args) {
        System.err.println("[RootServiceStarter] main() entry");
        if (Looper.getMainLooper() == null) {
            Looper.prepareMainLooper();
        }
        PrivilegedCoroutineGuard.installForRootStarter();

        RootUserService.CreatedService createdService = RootUserService.create(args);
        if (createdService == null) {
            Ln.e("[RootServiceStarter] RootUserService.create() returned null");
            System.exit(1);
            return;
        }
        System.err.println(formatServiceCreatedLog(createdService.token()));

        if (!sendBinder(createdService)) {
            Ln.e("[RootServiceStarter] sendBinder() failed");
            System.exit(1);
            return;
        }
        System.err.println("[RootServiceStarter] sendBinder() ok, entering Looper");

        Looper.loop();
        System.exit(0);
    }

    /**
     * 脱敏 bootstrap 一次性令牌（统一委托 {@link UnifiedRedactor#redactBootstrapToken}）：
     * 标准 UUID（>=16 字符）仅保留前 8 位用于与拉起事件关联，
     * 严禁在 `shizuku_launch_debug.log` / `root_launch_debug.log` 或 logcat 落盘完整 UUID。
     */
    public static String redactBootstrapToken(String token) {
        return UnifiedRedactor.redactBootstrapToken(token);
    }

    static String formatServiceCreatedLog(String token) {
        return "[RootServiceStarter] RootUserService.create() ok, token=" + redactBootstrapToken(token);
    }

    private static boolean sendBinder(RootUserService.CreatedService createdService) {
        RootServiceBootstrapClient.BootstrapResult result = RootServiceBootstrapClient.attachRemoteService(
                createdService.packageName(),
                createdService.userId(),
                createdService.token(),
                createdService.service()
        );
        if (result == null) {
            return false;
        }

        primeHeartbeat(createdService.service(), result.appPid());
        applyBootstrapDisplayOptions(createdService.service(), result.vdFocusBoost());

        IBinder service = createdService.service();
        try {
            IBinder.DeathRecipient recipient = () -> onAppGone("app binder died", service);
            IBinder lifecycleBinder = result.lifecycleBinder();
            lifecycleBinder.linkToDeath(recipient, 0);
            appLifecycleBinder = lifecycleBinder;
            appDeathRecipient = recipient;
            return true;
        } catch (Throwable tr) {
            Ln.e(TAG + ": failed to link app lifecycle binder", tr);
            return false;
        }
    }

    /** 只转发 destroy：两个 ClassLoader 各有一份 exiting，这边也去抢会截断业务侧的清理；转发不出去才自己退 */
    private static void onAppGone(String reason, IBinder service) {
        Ln.i(TAG + ": " + reason);
        if (!destroyService(service)) {
            ProcessExit.exit(reason, () -> {
            });
        }
    }

    /**
     * 提前武装 RemoteServiceImpl 的 /proc 看门狗；
     * 本 Starter 也用于启动 logcat 服务，非 RemoteService 的本地 binder 跳过
     */
    private static void primeHeartbeat(IBinder service, int appPid) {
        if (appPid <= 0) {
            return;
        }
        try {
            // 业务侧的 RemoteService 来自另一个 ClassLoader，instanceof 认不出来
            service.getClass().getMethod("heartbeat", int.class).invoke(service, appPid);
        } catch (NoSuchMethodException ignored) {
            // logcat 等非 RemoteService 子服务没有 heartbeat 方法，静默跳过
        } catch (Throwable tr) {
            Ln.w(TAG + ": prime heartbeat failed", tr);
        }
    }

    /** 仅对 RemoteService 主特权进程应用握手下发的虚拟屏焦点增强选项，logcat 子服务跳过。 */
    private static void applyBootstrapDisplayOptions(IBinder service, boolean vdFocusBoost) {
        try {
            if (service.queryLocalInterface(RemoteService.class.getName()) instanceof RemoteService) {
                VirtualDisplayManager.INSTANCE.setFocusBoostEnabled(vdFocusBoost);
            }
        } catch (Throwable tr) {
            Ln.w(TAG + ": apply bootstrap display options failed", tr);
        }
    }

    private static boolean destroyService(IBinder service) {
        if (service == null || !service.pingBinder()) {
            return false;
        }

        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            String descriptor = service.getInterfaceDescriptor();
            if (descriptor != null) {
                data.writeInterfaceToken(descriptor);
            }
            return service.transact(DESTROY_TRANSACTION_CODE, data, reply, Binder.FLAG_ONEWAY);
        } catch (Throwable tr) {
            Ln.w(TAG + ": destroy root remote service failed", tr);
            return false;
        } finally {
            data.recycle();
            reply.recycle();
        }
    }
}
