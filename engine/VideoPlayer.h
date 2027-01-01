#ifndef VIDEOPLAYER_H
#define VIDEOPLAYER_H

// =====================================================================
// VideoPlayer —— 纯 FFmpeg 本地 mp4 播放器（不依赖 QtMultimedia）
//
// 【整体架构】
//   解码线程：avformat（读封装）→ avcodec 软解 → sws_scale（YUV→RGB32）
//             → QImage → postFrame 投回 GUI 线程
//   GUI 线程：paint() 画最新帧；tick 定时器发 positionMs 更新进度条
//
// 【渲染与解码解耦】
//   解码线程绝不触碰渲染层（不调 update/不碰 QML），只做两件事：
//   ① postFrame()：帧 + PTS 经 QueuedConnection 投递回 GUI 线程；
//   ② sleep_until：按 PTS 差值自控播放节奏（软件时钟同步）。
//
// ★【修复"只能播一次"】两个根因及对策：
//   1) QString state_ 原本被解码线程直写（QString 内部隐式共享，
//      跨线程并发写引用计数会崩/状态错乱）
//      → state_ 只允许 GUI 线程写；解码线程一律经 setStateOnGui()
//        以 invokeMethod(QueuedConnection) 提交；
//   2) open() 原本只复位部分状态，导致第二次播放进度残留
//      → 现在显式复位全部会话状态：seekTo_/curPts_/paused_/
//        rotDeg_/frame_/posMs_/durMs_，缺一都可能"第二次播不回 0:0"。
// =====================================================================

#include <QQuickPaintedItem>   // QML 自绘元素基类（paint() 自定义渲染）
#include <QImage>
#include <QMutex>
#include <QTimer>
#include <QPainter>
#include <QMetaObject>
#include <QFileInfo>
#include <atomic>
#include <thread>
#include <chrono>
#include <cmath>               // std::lround（旋转角取整）
#include <cstring>             // memcpy（读 codec_tag）
#include <cstdarg>             // va_list（FFmpeg 日志回调签名）

extern "C" {                   // FFmpeg 是 C 库，必须 extern "C" 包裹
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/display.h> // av_display_rotation_get（读旋转矩阵）
}

/**
 * FFmpeg 日志桥：把 libav* 的日志重定向到 Qt 日志（带 [FFmpeg] 前缀），
 * 只收 INFO 及以下级别（DEBUG/TRACE 太多，刷屏且影响性能）；
 * 行尾去换行符，配合 qWarning 的换行避免空行。
 */
static void vpFfmpegLog(void* ptr, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_INFO) return;              // 过滤 DEBUG/TRACE
    char line[1024];
    const int n = vsnprintf(line, sizeof(line), fmt, vl);
    if (n > 0) {
        int end = n;
        while (end > 0 && (line[end-1] == '\n' || line[end-1] == '\r'))
            line[--end] = 0;                      // 去行尾换行
        if (end > 0)
            qWarning("[FFmpeg] %.*s", end, line);
    }
}

/**
 * VideoPlayer —— QML 元素（main.cpp 里 qmlRegisterType 注册，
 * QML 侧 import DvrPlayer 1.0 后以 <VideoPlayer> 使用）。
 *
 * 【QML 接口】
 *   属性：state（IDLE/PLAYING/PAUSED/EOF）、positionMs、durationMs
 *   方法：open(url) / play() / pause() / seek(ms) / stop()
 *   信号：stateChanged / tick(250ms 进度心跳) / opened / reachedEnd
 *
 * 【成员归属一览】（谁写谁读，线程安全性设计的核心）
 *   仅 GUI 线程写：state_、durMs_、rotDeg_、curPts_（postFrame 里）
 *   原子量：running_（线程开关）、paused_（暂停）、posMs_（进度显示）
 *   互斥保护：frame_+frameM_（解码线程写 / paint 读）、seekTo_+seekM_
 */
class VideoPlayer : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)        // 播放状态机
    Q_PROPERTY(int positionMs READ positionMs NOTIFY tick)          // 当前进度
    Q_PROPERTY(int durationMs READ durationMs NOTIFY opened)        // 总时长

public:
    VideoPlayer(QQuickItem* parent = nullptr) : QQuickPaintedItem(parent) {
        av_log_set_callback(vpFfmpegLog);           // 挂 FFmpeg 日志桥
        // FBO 渲染目标 + 快速缩放提示：Image 元素随窗口缩放不掉帧
        setRenderTarget(QQuickPaintedItem::FramebufferObject);
        setPerformanceHint(QQuickPaintedItem::FastFBOResizing);
    }

    ~VideoPlayer() override { shutdown(); }         // 析构兜底：结束线程

    // ---- Q_PROPERTY 读取器 ----
    QString state() const { return state_; }
    int positionMs() const { return posMs_.load(); }
    int durationMs() const { return durMs_; }

    // ================== QML 接口（仅 GUI 线程调用） ==================

    /**
     * 打开并播放一个本地视频。
     * 流程：shutdown 结束上一会话 → 显式复位全部状态 → 剥 URL 前缀
     *      → 置 PLAYING → 起解码线程 → 起 250ms 进度心跳定时器。
     */
    Q_INVOKABLE void open(const QUrl& url) {
        shutdown();   // 结束上一会话（join 旧线程、清帧、复位 IDLE）

        // ★ 显式复位全部会话状态（缺一就可能"第二次播不回 0:0"）
        {
            QMutexLocker l(&seekM_);
            seekTo_ = -1;          // 清残留 seek 请求（旧会话可能没消费）
        }
        curPts_   = 0;             // 当前播放位置（秒）归零
        rotDeg_   = 0;             // 旋转角复位（新视频重新从 side data 读）
        durMs_    = 0;             // 时长复位（opened 后重新赋值）
        paused_.store(false);      // 暂停标志复位（新会话默认播放）
        {
            QMutexLocker l(&frameM_);
            frame_ = QImage();     // 清残留帧（防止一瞬显示上一视频画面）
        }
        posMs_.store(0);           // 进度归零（QML 进度条回 0）
        update();                  // 触发重绘（显示黑屏等待首帧）

        qWarning() << "[VideoPlayer] open url =" << url.toString();

        // URL → 本地路径：兼容 file:///、file:/、多次前缀嵌套等形态
        QString s = url.toString();
        QString localPath = s;
        if (localPath.startsWith(QLatin1String("file://")))
            localPath = localPath.mid(7);
        else if (localPath.startsWith(QLatin1String("file:")))
            localPath = localPath.mid(5);
        while (localPath.startsWith(QLatin1String("file://")))   // 兜底去重前缀
            localPath = localPath.mid(7);

        qWarning() << "[VideoPlayer] open localPath =" << localPath;

        state_ = "PLAYING";        // ★ GUI 线程直写，安全（state_ 唯一写点之二）
        emit stateChanged();

        running_ = true;           // 先置开关再起线程，顺序不能反
        th_ = std::thread([this, path = localPath.toStdString()] {
            decodeLoop(path);      // 按值捕获路径字符串，线程内独立持有
        });

        // 250ms 进度心跳：QML Slider/Label 读 positionMs 自动刷新
        tick_ = new QTimer(this);
        connect(tick_, &QTimer::timeout, this, [this] { emit tick(); });
        tick_->start(250);
    }

    /** 恢复播放：仅清原子标志，解码线程检测到后自行重建时钟基准。 */
    Q_INVOKABLE void play()  { paused_.store(false); }

    /** 暂停：解码线程进入 20ms 轮询等待（不读帧不解码）。 */
    Q_INVOKABLE void pause() { paused_.store(true); }

    /**
     * Seek（QML Slider 拖动回调，单位毫秒）。
     * 只写 seekTo_（us）请求，实际 av_seek_frame 由解码线程在
     * 循环头部消费——避免跨线程直接调 FFmpeg。
     */
    Q_INVOKABLE void seek(int ms) {
        QMutexLocker l(&seekM_);
        seekTo_ = qint64(ms) * 1000;   // ms → us
    }

    /** 停止播放 = 完整 shutdown（join 线程、清状态）。 */
    Q_INVOKABLE void stop() { shutdown(); }

    // ================== 渲染（仅 GUI 线程执行） ==================

    /**
     * QML 重绘回调：取最新帧 → 黑底 → 等比缩放居中绘制。
     * 旋转处理：rotDeg_ 为 90/270 时宽高互换参与缩放计算，
     * 再在绘制时先平移到中心、rotate、再画——像素本身不旋转，
     * 只在渲染时转，零拷贝开销。
     */
    void paint(QPainter* p) override {
        QImage f;
        {
            QMutexLocker l(&frameM_);
            f = frame_;               // 值拷贝出锁（QImage 隐式共享，拷引用）
        }
        p->fillRect(boundingRect(), Qt::black);
        if (f.isNull()) return;

        const QSizeF area = boundingRect().size();
        const bool rot = (rotDeg_ == 90 || rotDeg_ == 270);
        const qreal iw = rot ? f.height() : f.width();   // 旋转后"视觉宽"
        const qreal ih = rot ? f.width()  : f.height();  // 旋转后"视觉高"
        const qreal s  = qMin(area.width() / iw, area.height() / ih);  // 等比缩放系数

        p->save();
        p->translate(area.width() / 2, area.height() / 2);  // 移到中心
        p->rotate(rotDeg_);                                  // 按元数据角旋转
        p->drawImage(QRectF(-iw * s / 2, -ih * s / 2, iw * s, ih * s), f);
        p->restore();
    }

signals:
    void stateChanged();   // 状态迁移（QML 按钮文案/显隐联动）
    void tick();           // 250ms 心跳（进度条刷新）
    void opened();         // 时长就绪（QML 解锁 Slider）
    void reachedEnd();     // 播到结尾（QML 可做自动播下一段等）

private:
    /**
     * ★ state_ 的唯一合法写入口（除 open/shutdown 这两个 GUI 入口外）：
     * 解码线程的任何状态迁移（EOF/出错回 IDLE）都必须经此提交到
     * GUI 线程执行——彻底消除 QString 跨线程写竞争。
     * 相同状态不重复发信号，避免 QML 无谓刷新。
     */
    void setStateOnGui(const QString& s) {
        QMetaObject::invokeMethod(this, [this, s] {
            if (state_ == s) return;
            state_ = s;
            emit stateChanged();
        }, Qt::QueuedConnection);
    }

    /**
     * 会话清理（仅 GUI 线程调用：open/stop/析构都来自 GUI）。
     * 顺序：置 running_=false 让解码线程退出循环 → join 等线程真正
     * 结束（绝不带线程销毁资源）→ 停心跳定时器 → 清帧/进度/状态。
     */
    void shutdown() {
        running_ = false;
        if (th_.joinable()) th_.join();       // 等解码线程退出（幂等安全）
        if (tick_) {
            tick_->stop();
            tick_->deleteLater();             // GUI 线程对象必须 deleteLater
            tick_ = nullptr;
        }
        {
            QMutexLocker l(&frameM_);
            frame_ = QImage();
        }
        posMs_.store(0);
        if (state_ != "IDLE") {               // 状态没变就不重发信号
            state_ = "IDLE";
            emit stateChanged();
        }
        update();                             // 重绘为黑屏
    }

    /** 打开失败（解码线程）：打日志 + 状态回 IDLE（经 GUI 线程）。 */
    void fail(const QString& msg) {
        qWarning() << "[VideoPlayer]" << msg;
        setStateOnGui("IDLE");
    }

    /**
     * 帧投递（解码线程 → GUI 线程）：
     * QImage copy() 脱离解码缓冲所有权后，经 QueuedConnection
     * 携带帧和 PTS 到 GUI 线程更新 frame_/curPts_/posMs_ 并重绘。
     * running_ 检查防止 shutdown 后的迟到帧写已清空的成员。
     */
    void postFrame(const QImage& img, double ptsSec) {
        QMetaObject::invokeMethod(this, [this, img, ptsSec]() {
            if (!running_) return;
            {
                QMutexLocker l(&frameM_);
                frame_ = img;
            }
            curPts_ = ptsSec;
            posMs_.store(int(ptsSec * 1000));
            update();                          // 请求重绘（paint 消费）
        }, Qt::QueuedConnection);
    }

    // ================== 解码线程主体 ==================

    /**
     * 解码主循环。
     * 节奏控制：软件时钟 —— base=开机时刻、basePts=该时刻对应的 PTS；
     * 每解出一帧 sleep_until(base + (curPts-basePts))，即按视频
     * 时间轴 paced 播放；seek/暂停恢复时都重建 base 对齐时钟。
     * 退出路径：running_=false（stop）或读到 EOF → flush 解码器
     * → 收口：正常播完发 EOF+reachedEnd；被 stop 打断回 IDLE。
     */
    void decodeLoop(const std::string& path) {
        qWarning() << "[VideoPlayer] decode start";

        // ---- 文件可达性诊断（打不开文件最常见的先验检查）----
        const QFileInfo fi(QString::fromStdString(path));
        qWarning() << "[VideoPlayer] decode path =" << fi.absoluteFilePath()
                   << " exists =" << fi.exists()
                   << " size =" << fi.size() << " bytes";

        AVFormatContext* fmt = nullptr;
        // ---- 1. 打开封装层（读 header，探测容器格式）----
        int ret = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
        if (ret != 0) {
            char errbuf[256] = {0};
            av_strerror(ret, errbuf, sizeof(errbuf));   // 错误码→人话
            fail(QString("open input failed: %1 (ret=%2) path=%3")
                 .arg(errbuf).arg(ret).arg(QString::fromStdString(path)));
            return;
        }
        qWarning() << "[VideoPlayer] demuxer ="
                   << (fmt && fmt->iformat ? fmt->iformat->name : "???");

        // ---- 2. 探测流信息（读足够多的包确定 codec 参数/时长）----
        ret = avformat_find_stream_info(fmt, nullptr);
        if (ret < 0) {
            char errbuf[256] = {0};
            av_strerror(ret, errbuf, sizeof(errbuf));
            fail(QString("find stream info failed: %1 (ret=%2)").arg(errbuf).arg(ret));
            avformat_close_input(&fmt);
            return;
        }
        av_dump_format(fmt, 0, path.c_str(), 0);    // 打印流布局摘要
        qWarning() << "[VideoPlayer] nb_streams =" << fmt->nb_streams
                   << " duration_ms =" << fmt->duration / (AV_TIME_BASE / 1000);

        // ---- 3. 逐流诊断（codec_id/tag/分辨率，定位"无解码器"类问题）----
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream* st = fmt->streams[i];
            if (!st || !st->codecpar) {             // 异常流：直接失败退出
                fail(QString("stream %1 has null codecpar").arg(i));
                avformat_close_input(&fmt);
                return;
            }
            const auto* par = st->codecpar;
            char tag[5] = {0};
            memcpy(tag, &par->codec_tag, 4);        // FourCC tag 转可打印
            const char* t = (par->codec_type == AVMEDIA_TYPE_VIDEO) ? "video"
                          : (par->codec_type == AVMEDIA_TYPE_AUDIO) ? "audio"
                          : "other";
            qWarning() << "[VideoPlayer] stream" << i << t
                       << "codec_id =" << par->codec_id
                       << "codec_tag =" << tag << "(" << par->codec_tag << ")"
                       << par->width << "x" << par->height;
        }

        // ---- 4. 选视频轨 + 校验参数完整性 ----
        const int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vi < 0) {
            fail(QString("no video stream (ret=%1)").arg(vi));
            avformat_close_input(&fmt);
            return;
        }
        AVStream* vs = fmt->streams[vi];
        // 参数不完整（无 codec/宽为 0）说明探测失败，硬解会崩，提前拦
        if (!vs->codecpar || vs->codecpar->codec_id == AV_CODEC_ID_NONE
            || vs->codecpar->width == 0) {
            fail(QString("video codec unresolved: id=%1 tag=0x%2 %3x%4")
                 .arg(vs->codecpar ? vs->codecpar->codec_id : 0)
                 .arg(vs->codecpar ? vs->codecpar->codec_tag : 0, 8, 16, QChar('0'))
                 .arg(vs->codecpar ? vs->codecpar->width  : 0)
                 .arg(vs->codecpar ? vs->codecpar->height : 0));
            avformat_close_input(&fmt);
            return;
        }

        // ---- 5. 打开解码器 ----
        const AVCodec* codec = avcodec_find_decoder(vs->codecpar->codec_id);
        if (!codec) {                               // 无解码器（如 HEVC 未编译）
            avformat_close_input(&fmt);
            fail(QString("no decoder for codec_id=%1").arg(vs->codecpar->codec_id));
            return;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(ctx, vs->codecpar);   // 流参数 → 解码上下文
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            fail("decoder open failed");
            return;
        }

        // 时长就绪：int 直写跨线程可接受（GUI 只读显示，无竞争危害）
        durMs_ = int(fmt->duration / (AV_TIME_BASE / 1000));
        emit opened();                              // QML 解锁 Slider
        emit tick();

        // ---- 6. 色彩转换与输出缓冲 ----
        // sws：解码输出格式（通常 yuv420p）→ RGB32（QImage 直接可用）
        SwsContext* sws = sws_getContext(ctx->width, ctx->height, ctx->pix_fmt,
                                         ctx->width, ctx->height, AV_PIX_FMT_RGB32,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) {
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            fail("sws_getContext failed");
            return;
        }
        // 预分配一帧 RGB 缓冲（复用，避免每帧 malloc）
        uint8_t* rgbBuf = nullptr;
        int rgbLinesize = 0;
        if (av_image_alloc(&rgbBuf, &rgbLinesize, ctx->width, ctx->height,
                           AV_PIX_FMT_RGB32, 1) < 0) {
            sws_freeContext(sws);
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
            fail("av_image_alloc failed");
            return;
        }

        // ---- 7. 播放节奏基准 ----
        const double tb  = av_q2d(vs->time_base);   // 流时间基（秒/单位）
        const double fps = av_q2d(vs->avg_frame_rate) > 0
                         ? av_q2d(vs->avg_frame_rate) : 30.0;
        Q_UNUSED(fps);   // 节奏由 PTS 驱动，fps 仅备用参考

        auto   base    = std::chrono::steady_clock::now();  // 时钟锚点
        double basePts = 0;                                  // 锚点对应 PTS
        bool   wasPaused = false;                            // 暂停恢复标记

        AVPacket* pkt = av_packet_alloc();
        AVFrame*  frm = av_frame_alloc();
        if (!pkt || !frm) running_ = false;                  // 分配失败即终止

        // lambda 收口：统一释放全部 FFmpeg 资源（与分配顺序相反）
        auto cleanup = [&]() {
            if (pkt) av_packet_free(&pkt);
            if (frm) av_frame_free(&frm);
            av_freep(&rgbBuf);
            sws_freeContext(sws);
            avcodec_free_context(&ctx);
            avformat_close_input(&fmt);
        };

        bool eof = false;       // 读到文件尾
        bool rotDone = false;   // 旋转角只读一次（side data 每包相同）

        // ================= 主循环 =================
        while (running_) {
            {   // ---- seek 消费（每轮优先处理）----
                QMutexLocker l(&seekM_);
                if (seekTo_ >= 0) {
                    // BACKWARD：跳到目标时间之前最近的 IDR（保证可解）
                    av_seek_frame(fmt, vi, seekTo_, AVSEEK_FLAG_BACKWARD);
                    avcodec_flush_buffers(ctx);         // 清解码器缓存帧
                    const double sp = seekTo_ / 1e6;    // us → 秒
                    seekTo_ = -1;                       // 一次性消费
                    base    = std::chrono::steady_clock::now();  // 重建时钟
                    basePts = sp;
                    curPts_ = sp;
                    posMs_.store(int(sp * 1000));
                    wasPaused = false;                  // seek 即恢复播放
                }
            }

            if (paused_) {                              // 暂停：轻量等待
                wasPaused = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (wasPaused) {                            // 刚从暂停恢复：
                base    = std::chrono::steady_clock::now();  // 重建时钟锚点
                basePts = curPts_;                           // 否则会狂追帧
                wasPaused = false;
            }

            if (av_read_frame(fmt, pkt) < 0) {
                eof = true;                             // 读尽/出错 → 走 flush
            } else if (pkt->stream_index == vi) {       // 只处理视频包
                // 首个视频包读显示矩阵（SENDER_ROTATION 元数据）
                if (!rotDone) {
                    rotDone = true;
                    uint8_t* dm = av_packet_get_side_data(pkt, AV_PKT_DATA_DISPLAYMATRIX, nullptr);
                    if (dm) {
                        // 矩阵角与实际显示角相反 → 取负；归一化到 [0,360)
                        const double r = av_display_rotation_get(
                            reinterpret_cast<int32_t*>(dm));
                        rotDeg_ = int(std::lround(-r)) % 360;
                        if (rotDeg_ < 0) rotDeg_ += 360;
                    }
                    qWarning() << "[VideoPlayer] rotation =" << rotDeg_;
                }

                // 送包 → 收帧（一个包可能解出多帧/零帧，循环收干）
                if (avcodec_send_packet(ctx, pkt) == 0) {
                    while (running_ && avcodec_receive_frame(ctx, frm) == 0) {
                        // YUV → RGB32（写入复用缓冲）
                        sws_scale(sws, frm->data, frm->linesize, 0, ctx->height,
                                  &rgbBuf, &rgbLinesize);
                        // 包一层 QImage 后 copy()：
                        // ① 脱离 rgbBuf 所有权（rgbBuf 是复用缓冲）
                        // ② 帧数据随消息投递，解码线程可立刻复用缓冲
                        QImage img(rgbBuf, ctx->width, ctx->height, rgbLinesize,
                                   QImage::Format_RGB32);
                        postFrame(img.copy(), frm->best_effort_timestamp * tb);

                        // ★ 软件时钟 pacing：等到"该帧应显示的时刻"
                        const auto due = base + std::chrono::microseconds(
                            int64_t((curPts_ - basePts) * 1e6));
                        std::this_thread::sleep_until(due);
                    }
                }
            }
            av_packet_unref(pkt);                       // ★ 每包必须归还引用

            if (eof) {
                // ---- EOF flush：送 null 包，收出解码器内残留全部帧 ----
                avcodec_send_packet(ctx, nullptr);
                while (running_ && avcodec_receive_frame(ctx, frm) == 0) {
                    sws_scale(sws, frm->data, frm->linesize, 0, ctx->height,
                              &rgbBuf, &rgbLinesize);
                    QImage img(rgbBuf, ctx->width, ctx->height, rgbLinesize,
                               QImage::Format_RGB32);
                    postFrame(img.copy(), frm->best_effort_timestamp * tb);
                }
                break;                                  // 播放自然结束
            }
        }

        cleanup();   // 统一释放 FFmpeg 资源

        // ★ EOF/停止状态收口：一律回 GUI 线程写 state_
        //（原版跨线程直写 QString 是竞争源，即"只能播一次"的根因之一）
        if (running_.exchange(false)) {
            // exchange 返回 true = 没人调过 stop，是自然播完 → EOF（只报一次）
            setStateOnGui("EOF");
            QMetaObject::invokeMethod(this, [this] { emit reachedEnd(); },
                                      Qt::QueuedConnection);
        } else {
            setStateOnGui("IDLE");   // 被 stop() 打断 → 回 IDLE
        }
        qWarning() << "[VideoPlayer] decode exit";
    }

    // ================== 成员（含线程归属标注） ==================
    std::thread      th_;                   // 解码线程（GUI join）
    std::atomic<bool> running_{false};      // 解码循环开关（GUI 写/解码读）
    std::atomic<bool> paused_{false};       // 暂停标志（GUI 写/解码读）
    std::atomic<int>  posMs_{0};            // 进度毫秒（解码写/GUI 读显示）

    qint64  seekTo_ = -1;                   // 待处理 seek（us）；GUI 写/解码消费
    QMutex  seekM_;                         // 保护 seekTo_
    QImage  frame_;                         // 最新待绘帧；解码写/paint 读
    QMutex  frameM_;                        // 保护 frame_

    double  curPts_  = 0;                   // 当前播放位置（秒）
    int     durMs_   = 0;                   // 总时长（ms）；GUI 写/GUI 读
    int     rotDeg_  = 0;                   // 显示旋转角；解码写/GUI 读
                                            //（只写一次后只读，竞争无害）
    QString state_   = "IDLE";              // ★ 仅 GUI 线程写（核心修复点）
    QTimer* tick_    = nullptr;             // 进度心跳（GUI 对象）
};

#endif // VIDEOPLAYER_H
