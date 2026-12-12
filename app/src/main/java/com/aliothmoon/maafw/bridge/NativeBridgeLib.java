package com.aliothmoon.maafw.bridge;

import android.graphics.Bitmap;
import android.view.Surface;

import com.aliothmoon.maafw.third.Ln;

import dalvik.annotation.optimization.FastNative;

public class NativeBridgeLib {
    public static boolean LOADED;

    static {
        try {
            System.loadLibrary("bridge");
            LOADED = true;
        } catch (Throwable e) {
            LOADED = false;
            Ln.e("NativeBridgeLib static initializer: ", e);
        }
    }

    // for test
    @FastNative
    public static native String ping();

    public static native Surface setupNativeCapturer(int width, int height);

    public static native void releaseNativeCapturer();

    // 不能 FastNative：destroy 收尾持锁 join 时，等锁的 binder 线程会拖住 GC
    public static native void setPreviewSurface(Object surface);

    /** 停渲染线程并断开预览 Surface，会阻塞到线程退出；进程退出前调，否则这块 Surface 下一个特权进程接不上 */
    public static native void shutdownPreview();

    /** 帧缓冲为空返回 null */
    public static native Bitmap getFrameBufferBitmap();

    @FastNative
    public static native long getFrameCount();

    /**
     * 把帧缓冲换成黑帧并把预览画黑，换了才返回 true；已经是黑帧、或 expectedFrameCount 之后又来过新帧时不动
     * 不计入 {@link #getFrameCount()}
     */
    public static native boolean blankFrame(long expectedFrameCount);

    /** 采集收尾停在哪一步，没在收尾返回空串 */
    public static native String describeReleaseStage();

    /**
     * 同锁快照 12 项原生帧健康指标（与 D-01 / bridge_frame_buffer.h 协议对齐）：
     * [0]=producedFrameSeq, [1]=lastNewFrameMs, [2]=frameAgeMs(-1 表示无新帧), [3]=bufferReadCount,
     * [4]=displayGeneration, [5]=width, [6]=height, [7]=lumaMin, [8]=lumaMax, [9]=lumaMean,
     * [10]=flagsBitmask(bit0=solidWhite,bit1=solidBlack,bit2=blankSeeded), [11]=contentHash
     */
    public static native long[] getFrameHealthMetrics();

    /** 通知原生采集与帧缓冲切换 displayGeneration，同步作废旧代次缓存帧。 */
    public static native void setCaptureDisplayGeneration(long generation);

}
