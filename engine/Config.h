#ifndef CONFIG_H
#define CONFIG_H

#include <QtGlobal>

/**
 * Config —— 全局编译期常量（录像/推流参数）。
 *
 * 设计说明：
 * - 全部为 constexpr：编译期确定，无运行时开销；
 * - 运行期可变的参数（服务器地址、协议等）放在 DvrSettings（JSON 落盘），
 *   两者分工：Config=硬件/格式相关不变量，DvrSettings=用户可改配置。
 */
struct Config {
    // ---------- 视频分辨率 ----------
    //   按 1920x1080 横屏开流；竖持拍摄的方向校正
    //   不在像素上做，而是把 SENSOR_ROTATION 写入 MP4/推流
    //   元数据，由播放端读取后自动转正显示。
    static constexpr int W = 1920;
    static constexpr int H = 1080;

    // 传感器安装角度：竖持=90；若壳体横装改回 0
    static constexpr int SENSOR_ROTATION = 90;

    // ---------- 帧率与码率 ----------
    static constexpr int FPS = 30;              // 30fps，行车记录仪常规
    static constexpr int BITRATE = 8'000'000;   // 8Mbps，1080p30 的较高画质档

    // ---------- GOP ----------
    // 1 秒一个 IDR（关键帧）。作用：
    // 1) 播放器 seek（拖进度条）最快只能跳到 IDR，GOP 越短 seek 越快；
    // 2) 推流端中途加入（RTSP/RTMP）必须等 IDR 才能开始解码，
    //    1s GOP = 观众最多等 1 秒看到画面。
    static constexpr int I_FRAME = 1;

    // ---------- 分段 ----------
    // 60 秒一段（环形录像）。单位微秒（us），与编码器/MP4 muxer 时间基一致。
    static constexpr qint64 SEGMENT_DURATION_US = 60'000'000;

    // ---------- 存储环形覆盖 ----------
    // 磁盘剩余空间低于该水位线时，StorageManager 删除最旧的
    // 未锁定段，保证录像永不因写满而中断。
    static constexpr qint64 KEEP_FREE_MB = 500;
};

#endif
