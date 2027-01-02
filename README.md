# StreamRec v0.1 —— Android 记录仪

基于 **Qt 6 / QML + Android NDK** 的记录仪应用，实现 1080p30 硬编码环形录像、60 秒自动分段、锁定段（event）保护、RTSP/RTMP 实时推流，以及纯 FFmpeg 本地回放。全程零拷贝架构，分段"秒切"，UI 永不因录像/推流故障卡死。

## 功能图
<img width="1080" height="2280" alt="9a56ad27c3f735fb3206bd94a04a41a3" src="https://github.com/user-attachments/assets/e86743bd-7507-46e9-8225-f58663e65bc9" />
<img width="1080" height="2280" alt="99f4317b8bdad37caf5a17416c8c2691" src="https://github.com/user-attachments/assets/10d86214-ef4b-48cc-8052-ab1d87f910af" />
<img width="1080" height="2280" alt="ccd3c995c21667cb9737ac3616d12265" src="https://github.com/user-attachments/assets/4f67bdfb-7502-43a7-8d03-1b51d276735c" />


## 目录

- [功能总览](#功能总览)
- [技术架构](#技术架构)
- [核心设计](#核心设计)
- [文件清单](#文件清单)
- [数据流](#数据流)
- [线程模型与生命周期管理](#线程模型与生命周期管理)
- [配置说明](#配置说明)
- [已知设计约束与坑](#已知设计约束与坑)
- [构建与部署](#构建与部署)
- [验证清单](#验证清单)

## 功能总览

| 功能 | 说明 |
|---|---|
| ◉ 录像 | 后置相机 1920×1080@30fps，H.264 硬编码 8Mbps，60 秒一段环形录像 |
| 🔒 锁定当前段 | 点按后下一个 IDR 边界立即切段，段移入 event/ 目录、event_ 前缀、永不自动删除 |
| ▶ 回归（回放） | 纯 FFmpeg 软解本地 mp4；列表合并 normal+event 两目录、按时间倒序、🔒标识锁定段 |
| ⚙ 设置 | 推流协议（RTSP/RTMP）与服务器地址，即改即落盘；端口自动跟随（8554↔1935） |
| 📡 推流 | 录像开始后自动推流至 MediaMTX 等服务器，csd 就绪后启动，状态实时显示 |
| 👁 预览 | 相机 YUV→RGB→QImage，经 QQuickImageProvider 在 QML 中显示 |

## 技术架构

    ┌─ QML (Main.qml) ──────────────── UI 三页签：录像 / 回归 / 设置
    │     ↕ contextProperty / qmlRegisterType
    ├─ RecordingEngine ─────────────── 核心状态机（IDLE→PREPARING→DRIVING）
    │     ├─ CameraController ──────── NDK camera2（横屏流+降级策略）
    │     ├─ VideoEncoder ──────────── MediaCodec H.264（输入 Surface 零拷贝）
    │     ├─ SegmentMuxerManager ───── 分段调度（IDR 边界秒切）
    │     │     └─ SegmentMuxer ────── AMediaMuxer MP4 封装（逐段）
    │     ├─ RtspPublisher ─────────── FFmpeg 推流（RTSP/RTMP 双协议）
    │     ├─ StorageManager ────────── 环形覆盖（normal/ 可删，event/ 豁免）
    │     ├─ DvrSettings ───────────── 运行期配置（JSON 即改即存）
    │     └─ PreviewProvider ───────── QML 预览帧桥
    ├─ PlaybackController ──────────── 回放列表（合并两目录）
    └─ VideoPlayer ─────────────────── FFmpeg 软解 + QQuickPaintedItem 渲染

## 核心设计

### 1. 零拷贝录像链路
相机 HAL → 编码器输入 Surface（VPU 内部传递，CPU 不碰像素）→ 编码 NALU → muxer 落盘 + 推流 feed 双路消费。1080p30 全程无 CPU 像素拷贝。

### 2. 分段"秒切"—— 换 muxer 不换编码器
编码器启动后**永不重启**（重启有黑帧、丢 GOP、200ms+ 停顿）。切换只在 **IDR 关键帧边界**完成：封旧段（写 moov）→ 开新段（新 muxer 喂 csd），切换耗时 0。GOP=1s，锁定/周期切换最多等 1 秒。

### 3. 锁定段（event）机制

    requestLock() → pendingRotate_=true（触发切段）+ pendingLock_=true（标记锁档）
    → 下一个 IDR 到达 → finishCurrent():
        stop() 写 moov（文件完整）→ rename → event/event_*.mp4 → 回调上报

- event/ 目录文件被 StorageManager 环形覆盖**完全豁免**；
- 回放列表合并扫描两目录，锁定段自动带 🔒。

### 4. 全链路"有界降级"

| 场景 | 策略 |
|---|---|
| 低端机 HAL 拒绝双输出流 | 相机会话降级为纯编码流（录像照常，预览关闭） |
| 推流服务器失联 | socket 超时 + interrupt_callback，连续 3 次写失败自停上报 |
| stop 时推流线程卡在网络 I/O | 2 秒看门狗，超时 detach + 泄漏对象保命 |
| stop 时 drain 线程卡死 | 3 秒看门狗，超时放弃会话对象（不 delete 使用中的对象），回 IDLE |
| 推流队列堆积 | 队列上限 60 帧，忙则丢帧，绝不阻塞录像落盘 |
| 录像盘满 | 水位线 500MB，只删 normal/ 最旧文件 |

### 5. 线程安全

- 所有跨线程请求用 **atomic 标志**（exchange(false) 一次性消费语义）；
- QString 等非原子类型**只允许 GUI 线程写**；
- 释放顺序铁律：muxer stop()（moov 落盘）→ delete → fclose；推流 trailer → avio_close → free。

## 文件清单

    ├── CMakeLists.txt
    ├── main.cpp                    应用装配：目录初始化、组件创建、QML 注入、权限申请
    ├── 3rdparty/ffmpeg/include     ffmpeg头文件
    ├── android/
    │   ├── libs/arm64-v8a          ffmpeg的so文件（libavformat/avcodec/swscale/libavutil）
    │   ├── AndroidManifest.xml     安卓权限配置文件
    │   ├── build.gradle            模块级 Gradle 构建脚本，可在这里添加 Android 平台的第三方库依赖
    ├── engine/
    │   ├── config.h                编译期常量（分辨率/码率/GOP/分段时长/水位线）
    │   ├── RecordingEngine.h/.cpp  核心状态机：start/stop/锁档/drain 线程/看门狗
    │   ├── CameraController.h      NDK camera2：枚举/开流/会话降级/预览 YUV→RGB
    │   ├── VideoEncoder.h          MediaCodec 硬编：输入 Surface、request-sync
    │   ├── SegmentMuxer.h          单段 MP4 封装：fd 管线、PTS 段内归零
    │   ├── SegmentMuxerManager.h   分段调度：IDR 边界切换、锁档 rename、水位清理
    │   ├── StorageManager.h        存储布局、环形覆盖（event 豁免）
    │   ├── DvrSettings.h           JSON 配置即改即存
    │   ├── PreviewProvider.h       QQuickImageProvider 预览桥
    │   ├── PlaybackController.h    回放列表（normal+event 合并、时间倒序）
    │   ├── RtspPublisher.h         FFmpeg 推流（RTSP TCP / RTMP FLV）
    │   └── VideoPlayer.h           FFmpeg 软解播放器（时钟 pacing/seek/旋转/EOF）
    └── Main.qml                    三页签 UI：录像页/回放页/设置页

## 数据流

### 录像

    相机(HAL) ─Surface─▶ VideoEncoder ─drain线程─▶ SegmentMuxerManager
                            │                        ├─▶ SegmentMuxer ─▶ records/normal/rec_*.mp4
                            │                        └─(锁档) rename ▶ records/event/event_*.mp4
                            └─feed─▶ RtspPublisher ─▶ MediaMTX (RTSP:8554 / RTMP:1935)
#### 详细流程
    一次采集、两路分叉：摄像头每采一帧，HAL 同时写进两个输出目标——一路进编码器 Surface（往下走编码→录像→推流），一路进 ImageReader（往下走预览显示）。下面按"打开→预览→推流"串成完整闭环，并标出每步跑在哪个线程。
```
                    ┌─────────────────────────┐
                    │   ① 编码器先行 (MediaCodec) │  先建 H.264 硬编
                    │   暴露一个输入 Surface      │  给相机当写入目标
                    └────────────┬────────────┘
                                 │ Surface(零拷贝)
                                 ▼
   ┌──────────────────────────────────────────────────┐
   │        ② 打开摄像头 (NDK camera2)                    │
   │  ACameraManager 枚举后置 → openCamera → createSession │
   │  把「编码器Surface + 预览Surface」设为两路输出          │
   └───────────┬──────────────────────┬───────────────┘
        RECORD 路(进编码)         PREVIEW 路(不进编码)
               │                      │
               ▼                      ▼
   ┌───────────────────┐   ┌────────────────────────┐
   │ ③ 硬件编码          │   │ ④ 预览显示 (Qt 图像管线)   │
   │  Surface 直入 VPU   │   │  ImageReader 取最新帧     │
   │  H.264 码流 + csd   │   │  → YUV转RGB → 旋转 → QML  │
   └─────────┬─────────┘   └────────────────────────┘
             │  编码帧
        ┌────┴─────────────────┐
        ▼                      ▼
 ┌──────────────┐     ┌────────────────────────────┐
 │ ⑤ 录像落盘     │     │ ⑥ 推流 (FFmpeg libavformat)   │
 │ NdkMediaMuxer │     │  非阻塞队列 → RTSP/RTMP        │
 │ 分段写 MP4     │     │  90kHz时基 / IDR标关键帧        │
 └──────────────┘     └────────────────────────────┘
                                 │
                          MediaMTX / RTMP服务器
```
### 回放

    PlaybackController.list() ─▶ QML ListView（深色选中高亮、🔒锁定标识）
         └▶ VideoPlayer.open(file://...) ─▶ FFmpeg 解码线程 ─▶ postFrame ─▶ paint()

## 线程模型与生命周期管理

| 线程 | 职责 | 退出保障 |
|---|---|---|
| GUI（Qt 主线程） | QML/信号槽、start/stop 入口、paint | — |
| 相机回调线程 | onImage/onDisconnected | 结果经 invokeMethod(Queued) 切回主线程 |
| drain 线程 | dequeue 编码输出 → 落盘 + 推流 feed | stop → 推流先停（解除 feed 阻塞）→ 3s 看门狗 |
| 推流 worker 线程 | FFmpeg connect/write_header/write_frame | abort 标志打断一切 I/O；stop 2s 看门狗 |
| teardown 线程 | stop 的后台收口 | detach，不阻塞 UI |

**并发防重入**：start() 检查非 IDLE / stopping_ CAS / drainActive_ 三重条件；stop() 用 CAS 抢占收口权，并发调用只有一个真正执行。

## 配置说明

### 编译期（config.h）

    W=1920, H=1080        # HAL 仅接受横屏流，竖持靠元数据旋转
    FPS=30, BITRATE=8Mbps
    I_FRAME=1             # 1s GOP：seek 快 + 推流观众秒开
    SEGMENT_DURATION_US=60s
    KEEP_FREE_MB=500      # 环形覆盖水位线

### 运行期（settings.json，即改即存）

- `streamProtocol`：RTSP（默认，端口 8554）/ RTMP（端口 1935），切换自动换端口；
- `streamUrl`：纯 `host:port/path`（如 `192.168.10.8:8554/live`），前缀由协议动态拼接。

### 存储布局

    <app私有目录>/files/records/
      ├── normal/   rec_YYYYMMDD_hhmmss.mp4     普通段（可被环形覆盖）
      └── event/    event_YYYYMMDD_hhmmss.mp4   锁定段（永不自动删除）

## 已知设计约束与坑

1. **HAL 只接受横屏视频流**：1080x1920 会被 configure_streams 拒绝（EINVAL）。竖持方向校正通过 SENSOR_ROTATION=90 写入容器元数据（display matrix），播放端读取后渲染时旋转——像素流本身始终 1920×1080。
2. **NDK 色彩格式魔数**：COLOR_FormatSurface (0x7F000789) 头文件未暴露，需手写同值。
3. **AMediaMuxer 只收 fd**：先 fopen 再 fileno()；释放必须 **muxer delete 先于 fclose**。
4. **request-sync 是字符串键**：NDK 头文件无对应常量；AMediaCodec_setParameters 异步生效。
5. **推流 URL 前缀剥离**：不能用 section("//",1)（无 // 时返回空串清空主机），需显式匹配 rtsp:// / rtmp:// 前缀后 mid 剥离。
6. **推流卡死降级即泄漏**：stopPush() 返回 false 时必须 release() 而非 reset()——对象正被卡住的线程使用，delete 会 UAF。
7. **相机权限**：Qt6.5 跨平台权限 API 异步申请；真正的失败兜底由 CameraController::notifyReady 报告。

## 构建与部署

依赖：

    Qt 6.8（Android kit）+ Android NDK + FFmpeg（libavformat/avcodec/swscale/libavutil）

构建：

    # Qt Creator 直接构建部署 Android APK；或命令行：
    qmake && make && make install APK

CMakeLists.txt内容
```CMakeLists
cmake_minimum_required(VERSION 3.16)

project(StreamRec VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Core Quick Qml)

qt_standard_project_setup(REQUIRES 6.8)

qt_add_executable(appStreamRec
    main.cpp
    engine/RecordingEngine.cpp
    engine/Config.h
    engine/DvrSettings.h
    engine/StorageManager.h
    engine/CameraController.h
    engine/VideoEncoder.h
    engine/SegmentMuxer.h
    engine/RecordingEngine.h
    engine/CameraController.h
    engine/RtspPublisher.h
    engine/PreviewProvider.h
    engine/PlaybackController.h
    engine/VideoPlayer.h
    engine/SegmentMuxerManager.h
)

qt_add_qml_module(appStreamRec
    URI StreamRec
    QML_FILES
        Main.qml
)

# Qt for iOS sets MACOSX_BUNDLE_GUI_IDENTIFIER automatically since Qt 6.1.
# If you are developing for iOS or macOS you should consider setting an
# explicit, fixed bundle identifier manually though.
set_target_properties(appStreamRec PROPERTIES
#    MACOSX_BUNDLE_GUI_IDENTIFIER com.example.appStreamRec
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    MACOSX_BUNDLE TRUE
    WIN32_EXECUTABLE TRUE
)

target_link_libraries(appStreamRec
    PRIVATE Qt6::Quick
    Qt6::Core
    Qt6::Qml
    mediandk       # AMediaCodec / AMediaFormat / AMediaMuxer
    camera2ndk     # ACameraManager / ACameraDevice / ACaptureRequest
    android        # ANativeWindow
    log            # __android_log_print
)

# FFmpeg
set(FFMPEG_DIR ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg)
set(FFMPEG_LIB ${CMAKE_CURRENT_SOURCE_DIR}/android/libs/${ANDROID_ABI})
target_include_directories(appStreamRec PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${FFMPEG_DIR}/include
)

if(ANDROID)
    target_link_libraries(appStreamRec PRIVATE
        ${FFMPEG_LIB}/libavformat.so
        ${FFMPEG_LIB}/libavcodec.so
        ${FFMPEG_LIB}/libavutil.so
        ${FFMPEG_LIB}/libswscale.so
        ${FFMPEG_LIB}/libswresample.so
    )
endif()

set_target_properties(appStreamRec PROPERTIES
    QT_ANDROID_MIN_SDK_VERSION 24      # AMediaMuxer 需要 API 24
    QT_ANDROID_PACKAGE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android"
)

include(GNUInstallDirs)
install(TARGETS appStreamRec
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

```

FFmpeg编译：

```bash
#!/bin/bash
set -e

FFMPEG_VER=6.1.1
NDK=${ANDROID_NDK_ROOT:-$HOME/Android/Sdk/ndk/27.2.12479018}
API=24
ARCH=aarch64

# NDK 里确认实际的 clang 文件名
ls $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/ | grep aarch64

TOOLCHAIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64

# 下载源码
wget -c https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz
rm -rf ffmpeg-$FFMPEG_VER
tar xf ffmpeg-$FFMPEG_VER.tar.xz
cd ffmpeg-$FFMPEG_VER

export PKG_CONFIG_PATH=""
export CC=$TOOLCHAIN/bin/aarch64-linux-android$API-clang
export CXX=$TOOLCHAIN/bin/aarch64-linux-android$API-clang++
export SYSROOT=$TOOLCHAIN/sysroot

./configure \
  --prefix=$(pwd)/out/arm64-v8a \
  --target-os=android \
  --arch=$ARCH \
  --cpu=armv8-a \
  --enable-cross-compile \
  --sysroot=$SYSROOT \
  --cc=$CC \
  --cxx=$CXX \
  --enable-shared --disable-static \
  --disable-programs --disable-doc --disable-debug \
  --disable-everything \
  --enable-network \
  --enable-protocol=file,tcp,udp,rtp,rtsp,rtmp,rtmps,http,https \
  --enable-demuxer=rtsp,h264,hevc,mpegts,flv,live_flv,mov \
  --enable-muxer=rtsp,rtp,flv,mp4 \
  --enable-filter=scale,format \
  --enable-decoder=h264,hevc,aac \
  --enable-parser=h264,hevc,aac \
  --enable-swscale \
  --enable-small

make -j$(nproc)
make install STRIP=$TOOLCHAIN/bin/llvm-strip

echo "=========================================="
echo "编译完成！"
cd -
mkdir -p ffmpeg_install
cp -rf ./ffmpeg-6.1.1/out/arm64-v8a/include ffmpeg_install/
mkdir -p ffmpeg_install/android/libs/arm64-v8a
cp ./ffmpeg-6.1.1/out/arm64-v8a/lib/*.so ffmpeg_install/android/libs/arm64-v8a/
echo "=========================================="
echo "头文件及so库目录：ffmpeg_install"
```
编解码关注--enable-protocol、--enable-demuxer、--enable-muxer这3个配置参数

推流服务器（可选，MediaMTX 示例）：

    # mediamtx.yml 中启用：
    rtspAddress: :8554
    rtmpAddress: :1935

## 验证清单

| # | 验证项 | 预期 |
|---|---|---|
| 1 | 开始录像 | 状态 DRIVING，预览显示，推流状态"推流中" |
| 2 | 录满 60s | 日志 `[seg] rec_*.mp4 60.0s x.xMB`，列表自动刷新 |
| 3 | 点【锁定当前段】 | ≤1s 内切段，日志出现 event_*.mp4，列表带 🔒 |
| 4 | 连续多次锁定 | 每次都成功切段，event/ 下多段 |
| 5 | 回放页点列表项 | 该项深色高亮，视频正常播放 |
| 6 | 拖进度条 | seek 生效，进度正确 |
| 7 | 播放结束 | 状态 EOF，可点重播 |
| 8 | 删除当前播放项 | 高亮消失，文件删除 |
| 9 | 停止录像 | 按钮短暂置灰后回可用，最后一段完整可播 |
| 10 | 关闭服务器后停止 | 2s 内 UI 恢复，不卡死不崩溃 |
| 11 | 第二次播放 | 进度从 0:00 开始（"只能播一次"已修复） |
| 12 | 盘满继续录 | 自动删最旧 normal/ 段，event/ 段保留 |

---

# 与被项目相关的应用工具
## RTSP/RTMP流媒体服务器和推流端
见https://github.com/ocy-org/FFmpeg-rtsprtmp


*StreamRec v0.1 · Qt6 / QML · Android NDK camera2 / MediaCodec / MediaMuxer · FFmpeg*
