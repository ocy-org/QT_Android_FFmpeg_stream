#ifndef VIDEOENCODER_H
#define VIDEOENCODER_H

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>
#include "Config.h"

/**
 * VideoEncoder —— MediaCodec H.264 硬编码器（VPU）。
 *
 * 【零拷贝原理】
 *   不走"相机帧→CPU 拷贝→塞给编码器"的慢路径，而是
 *   createInputSurface() 让编码器暴露一个 Surface，
 *   相机 HAL 直接把帧写入编码器输入——全程 GPU/VPU 内部
 *   传递，CPU 不碰像素，1080p30 轻松跑满。
 *
 * 【生命周期】
 *   create → (相机把 Surface 设为 RECORD 输出) → 持续编码
 *   → release（停止编码器并释放 Surface 引用）。
 *   与 SegmentMuxerManager 的"换 muxer 不换编码器"配合，
 *   录像全程编码器零次重启——行车记录仪秒切的关键。
 */
class VideoEncoder {
public:
    /**
     * 创建并启动编码器，返回输入 Surface 给相机挂载。
     * 参数全部来自 Config：1920x1080@30fps、8Mbps、1s GOP。
     * 失败路径：创建/配置/Surface/start 任一步失败 → 返回 false，
     * 调用方（RecordingEngine::start）负责兜底收口。
     */
    bool create(ANativeWindow** outWindow) {
        AMediaFormat* fmt = AMediaFormat_new();
        AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH,  Config::W);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, Config::H);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_BIT_RATE,      Config::BITRATE);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE,    Config::FPS);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, Config::I_FRAME);
        // 0x7F000789 = COLOR_FormatSurface
        // NDK 头文件没暴露这个枚举（Java 层有），只能用同值魔数；
        // 表明输入来自 Surface 而非 CPU 侧 byte buffer
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 2130708361);

        codec_ = AMediaCodec_createEncoderByType("video/avc");
        // 三步链式：创建成功 && 配置成功 && 拿到输入 Surface
        const bool ok = codec_ &&
                        AMediaCodec_configure(codec_, fmt, nullptr, nullptr,
                                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK &&
                        AMediaCodec_createInputSurface(codec_, outWindow) == AMEDIA_OK;
        AMediaFormat_delete(fmt);
        if (!ok) return false;

        window_ = *outWindow;
        // ★ acquire 持引用：防止相机还在往 Surface 写帧时，
        //   上层提前释放窗口导致 UAF 崩溃
        ANativeWindow_acquire(window_);
        return AMediaCodec_start(codec_) == AMEDIA_OK;
    }

    /** 暴露编码器句柄：drain 线程 dequeue 输出、取 csd 都要用。 */
    AMediaCodec* get() const { return codec_; }

    /**
     * 主动请求一个 IDR（锁定当前段时立即切段的信号源）。
     * ★ NDK 坑：键名是字符串 "request-sync"，不是头文件里的常量；
     *   AMediaCodec_setParameters 是异步的——下一个编码出的帧
     *   才是 IDR，drain 侧据此在 IDR 边界切段。
     */
    void requestSyncFrame() {
        if (!codec_) return;
        AMediaFormat* p = AMediaFormat_new();
        AMediaFormat_setInt32(p, "request-sync", 0);
        AMediaCodec_setParameters(codec_, p);
        AMediaFormat_delete(p);
    }

    /** 停止并释放。顺序：stop → delete 编码器 → release Surface 引用。 */
    void release() {
        if (codec_) {
            AMediaCodec_stop(codec_);
            AMediaCodec_delete(codec_);
            codec_ = nullptr;
        }
        if (window_) {                    // 与 create 里的 acquire 配对
            ANativeWindow_release(window_);
            window_ = nullptr;
        }
    }

private:
    AMediaCodec*  codec_  = nullptr;   // 编码器实例
    ANativeWindow* window_ = nullptr;  // 输入 Surface（持引用计数）
};

#endif // VIDEOENCODER_H
