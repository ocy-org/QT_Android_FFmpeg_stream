#include "RecordingEngine.h"
#include <QFileInfo>
#include <QMetaObject>
#include <chrono>
#include <android/log.h>

#define TAG "StreamRec"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  TAG, __VA_ARGS__)

RecordingEngine::RecordingEngine(DvrSettings* settings, StorageManager* storage,
                                 PreviewProvider* preview, QObject* parent)
    : QObject(parent), settings_(settings), storage_(storage), preview_(preview) {}

/** 析构兜底：忘调 stop 时保证不留下孤儿线程。 */
RecordingEngine::~RecordingEngine() { stop(); }

/** 状态迁移：只在文本真正变化时发信号，避免 QML 无谓重绘。 */
void RecordingEngine::setState(int s) {
    const QString t = (s == Idle)      ? QStringLiteral("IDLE")
                    : (s == Preparing) ? QStringLiteral("PREPARING")
                                       : QStringLiteral("DRIVING");
    if (t != statusText_) { statusText_ = t; emit statusChanged(t); }
}

/** 推流状态更新：可能从 drain 线程来 → 统一切回主线程再改成员/发信号。 */
void RecordingEngine::setPushStatus(const QString& s) {
    QMetaObject::invokeMethod(this, [this, s] {
        if (s != pushStatus_) { pushStatus_ = s; emit pushStatusChanged(s); }
    }, Qt::QueuedConnection);
}

/** QML 加载完成后重发全部信号：把持久化配置/当前状态刷进控件初始值。 */
void RecordingEngine::refreshUi() {
    emit statusChanged(statusText_);
    emit streamUrlChanged(streamUrl());
    emit streamProtocolChanged(streamProtocol());
    emit pushStatusChanged(pushStatus_);
    emit previewUrlChanged(previewUrl_);
}

/** 写推流地址：去空白 → 存 JSON（即改即落盘）→ 发信号 + 日志。 */
void RecordingEngine::setStreamUrl(const QString& url) {
    const QString trimmed = url.trimmed();
    if (settings_) settings_->setStreamUrl(trimmed);
    emit streamUrlChanged(streamUrl());
    emit logMessage(QStringLiteral("[settings] streamUrl = %1")
                    .arg(trimmed.isEmpty() ? QStringLiteral("(空)") : trimmed));
}

/** 写推流协议：同上。 */
void RecordingEngine::setStreamProtocol(const QString& p) {
    if (settings_) settings_->setStreamProtocol(p);
    emit streamProtocolChanged(streamProtocol());
    emit logMessage(QStringLiteral("[settings] protocol = %1").arg(streamProtocol()));
}

// =====================================================================
// 启动链：start（主线程）→ 建编码器 → 异步开相机 → 回调切回主线程
//        → beginSession（建分段器 + 起 drain 线程）→ DRIVING
// =====================================================================

void RecordingEngine::start() {
    // ★ 三重防重入：非 IDLE、正在收口（stopping_）、drain 卡死残留
    //  （drainActive_）——任一成立都拒绝启动，避免线程还占着
    //   encoder_/muxerMgr_ 时二次创建导致 UAF
    if (statusText_ != "IDLE" || stopping_.load() || drainActive_.load()) return;

    setState(Preparing);      // 按钮立刻置灰（QML 由 enabled:!busy 驱动）
    pushTried_ = false;       // 本次录像推流机会重置
    csd_.clear();

    // ---- 第一步：创建编码器，拿到输入 Surface ----
    ANativeWindow* win = nullptr;
    if (!encoder_.create(&win)) {
        emit onErrorOccurred(QStringLiteral("encoder create failed"));
        encoder_.release();   // 半初始化也要收干净
        setState(Idle);
        return;
    }

    // ---- 第二步：异步开相机（Surface 挂 RECORD 输出）----
    // ready 回调：err 空 → beginSession；否则报错并自动 stop 兜底
    camera_ = std::make_unique<CameraController>();
    camera_->open(win,
        [this](const QString& err) {              // 会话就绪/失败（相机线程）
            QMetaObject::invokeMethod(this, [this, err] {
                if (err.isEmpty()) { beginSession(); return; }
                emit onErrorOccurred(QStringLiteral("camera: %1").arg(err));
                stop();                            // 相机失败 → 完整收口回 IDLE
            }, Qt::QueuedConnection);
        },
        [this](QImage img) {                       // 预览帧（相机线程）
            // QImage 隐式共享，跨线程传值安全（拷贝引用计数）
            QMetaObject::invokeMethod(this, [this, img] { onPreviewImage(img); },
                                      Qt::QueuedConnection);
        });
}

/** 相机就绪（主线程）：建分段管理器 → 起 drain 线程 → 进入 DRIVING。 */
void RecordingEngine::beginSession() {
    // 段完成回调：muxer 线程 → 切回主线程 → 日志 + segmentFinished
    // （QML 收到后 playList.reload() 刷新回放列表）
    muxerMgr_ = std::make_unique<SegmentMuxerManager>(*storage_,
        [this](const QString& f, qint64 dur, qint64 bytes) {
            QMetaObject::invokeMethod(this, [this, f, dur, bytes] {
                const QString name = QFileInfo(f).fileName();
                emit logMessage(QStringLiteral("[seg] %1 %2s %3MB")
                                .arg(name).arg(dur / 1'000'000)
                                .arg(QString::number(bytes / (1024.0 * 1024.0), 'f', 1)));
                emit segmentFinished(name, dur, bytes);
            }, Qt::QueuedConnection);
        });

    muxerMgr_->attach(encoder_.get());   // 注入编码器句柄（csd 提取用）
    drainActive_ = true;                 // ★ 看门狗标记：线程即将存活
    running_     = true;
    drain_ = std::thread(&RecordingEngine::drainLoop, this);
    setState(Driving);
}

/**
 * drain 线程主循环：把编码器输出搬走。
 * 三类事件：
 * ① OUTPUT_FORMAT_CHANGED（仅第一次）：打开第一段 muxer
 *    （此时 format 里带 csd，addTrack 需要）；
 * ② OUTPUT_BUFFERS_CHANGED：忽略；
 * ③ idx>=0 正常帧：
 *    - CODEC_CONFIG flag = csd（SPS+PPS 二合一包）→ 缓存 + 启动推流；
 *    - 普通帧 → muxer 落盘（含切段判断）+ 推流 feed（双路消费）。
 * 每帧必须 releaseOutputBuffer 归还编码器，否则 3 帧后整个流水线停摆。
 */
void RecordingEngine::drainLoop() {
    AMediaCodec* codec = encoder_.get();
    bool firstFormatHandled = false;

    while (running_) {
        AMediaCodecBufferInfo info{};
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000); // 10ms 超时
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            if (!firstFormatHandled) {
                muxerMgr_->openFirstSegment();  // format 含 csd → addTrack+start
                firstFormatHandled = true;
            }
        } else if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            // ignore
        } else if (idx >= 0) {
            size_t outSize = 0;
            uint8_t* data = AMediaCodec_getOutputBuffer(codec, idx, &outSize);
            if (data && info.size > 0) {
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
                    csd_.assign(data + info.offset, data + info.offset + info.size);
                    startPush();                // csd 到手 → 推流可启动
                } else {
                    muxerMgr_->write(data, info);               // 落盘（含切段）
                    if (pusher_ && pusher_->running())
                        pusher_->feed(data + info.offset, int(info.size),
                                      info.presentationTimeUs);  // 推流（RTSP/RTMP）
                }
            }
            AMediaCodec_releaseOutputBuffer(codec, idx, false);  // ★ 必须归还
        }
    }
    drainActive_ = false;   // ★ 先标记退出，teardown 看门狗据此放行
    LOGI("drain loop exited");
}

/**
 * 锁定当前段（UI 按钮回调）：
 * ① requestSyncFrame：请求编码器立即出一个 IDR（下一个关键帧到达即切）；
 * ② requestLock：置 rotate+lock 双标志 → IDR 边界切下的段
 *    经 normal→event 改名入 event/，带 event_ 前缀。
 * 必须在 DRIVING 且分段器存在时才有效。
 */
void RecordingEngine::lockCurrentSegment() {
    if (statusText_ != "DRIVING" || !muxerMgr_) return;
    encoder_.requestSyncFrame();   // 先请求 IDR
    muxerMgr_->requestLock();      // IDR 到达时切段 → event/
}

// =====================================================================
// ★ stop：只打标记 + 起后台线程，主线程立即返回（UI 不卡死）
// =====================================================================

void RecordingEngine::stop() {
    bool expected = false;
    // CAS 抢占收口权：并发 stop 只有一个真正执行
    if (!stopping_.compare_exchange_strong(expected, true)) return;
    setState(Preparing);   // 按钮立刻置灰，防连点
    std::thread([this] {
        teardown();
        stopping_ = false;   // 收口完毕，允许下次 start
    }).detach();             // detach：收口线程独立完成，不阻塞调用方
}

/**
 * 后台收口。顺序关键：
 *   ① running_=false 让 drain 退出循环；
 *   ② 先停推流 —— 解除 drain 里 feed() 可能的网络阻塞，drain 才走得动；
 *   ③ 看门狗等 drain 最多 3 秒：
 *      - 正常退出 → join，走标准收口（关相机 → muxer 写 moov → 关编码器）；
 *      - 卡死     → 降级：detach 线程 + release() 放弃所有权
 *        （不调 release()/delete——对象正被卡住的线程使用，删了会崩），
 *        宁可内存泄漏也要保进程与 UI 存活。
 * 任何路径最终都回 IDLE。
 */
void RecordingEngine::teardown() {
    LOGI("teardown: begin");
    running_ = false;                       // ★ 顺序关键：先停推流解除 feed 阻塞
    LOGI("teardown: stop push");
    stopPush();

    // ---- 看门狗：drain 最多等 3 秒，卡住就降级，绝不无限等 ----
    LOGI("teardown: join drain");
    if (drain_.joinable()) {
        bool exited = false;
        for (int i = 0; i < 300; ++i) {     // 300 × 10ms = 3s
            if (!drainActive_.load()) { exited = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (exited) {
            drain_.join();
            LOGI("teardown: drain joined");
        } else {
            // drain 卡在推流 feed（socket 写无限阻塞）：
            // 不能 join（永远等不到），也不能释放它正在用的对象（会崩）。
            // 降级：放弃所有权，让卡住的线程自生自灭，保进程与 UI 存活。
            LOGW("teardown: drain stuck (pusher feed blocked?), abandon session");
            drain_.detach();
            muxerMgr_.release();    // 只放弃所有权，不调 release()/delete
            camera_.release();
            pusher_.release();
            csd_.clear();
            pushTried_ = false;
            QMetaObject::invokeMethod(this, [this] { setState(Idle); },
                                      Qt::QueuedConnection);
            LOGW("teardown: done (degraded)");
            // ★ 看到这行 = 推流阻塞触发降级
            return;
        }
    }

    // ---- 标准收口：与创建顺序相反 ----
    LOGI("teardown: close camera");
    if (camera_) { camera_->close(); camera_.reset(); }

    LOGI("teardown: muxer release (write moov)");
    if (muxerMgr_) { muxerMgr_->release(); muxerMgr_.reset(); }  // ★ moov 落盘点

    LOGI("teardown: encoder release");
    encoder_.release();
    csd_.clear();
    pushTried_ = false;

    QMetaObject::invokeMethod(this, [this] { setState(Idle); }, Qt::QueuedConnection);
    LOGI("teardown: done");
}

// =====================================================================
// 预览与推流
// =====================================================================

/** 预览帧（主线程）：塞 provider → URL 序号+1 迫使 QML Image 重载。 */
void RecordingEngine::onPreviewImage(QImage img) {
    if (!preview_ || img.isNull()) return;
    preview_->setImage(img);
    previewUrl_ = QStringLiteral("image://preview/%1").arg(++previewSeq_);
    emit previewUrlChanged(previewUrl_);
}

/**
 * 启动推流（drain 线程，csd 到手时调用；一次录像只试一次）。
 * 步骤：
 * ① 剥掉任何已有协议前缀 → 得纯 host:port/path；
 *    ★ 不能用 section("//",1)：URL 无 "//" 时返回空串，主机被清空！
 * ② 按所选协议拼正确前缀（RTMP→rtmp://，否则 rtsp://）；
 * ③ 空主机直接判"未配置"，不浪费一次连接；
 * ④ 建 RtspPublisher，日志映射成推流状态（推流中/中断/失败…）。
 */
void RecordingEngine::startPush() {
    if (pushTried_) return;         // 只尝试一次：失败不重试（防日志刷屏）
    pushTried_ = true;

    QString url = streamUrl().trimmed();
    if (url.isEmpty() || csd_.empty()) {
        setPushStatus(QStringLiteral("未配置"));
        return;
    }

    // ★ 先剥掉任何已有协议前缀，得到纯 host:port/path
    QString bare = url;
    if (bare.startsWith(QStringLiteral("rtsp://"), Qt::CaseInsensitive)) bare = bare.mid(7);
    else if (bare.startsWith(QStringLiteral("rtmp://"), Qt::CaseInsensitive)) bare = bare.mid(7);

    // ★ 再按所选协议拼上正确前缀
    const QString proto = streamProtocol();          // "RTSP" / "RTMP"
    if (proto == QStringLiteral("RTMP")) url = QStringLiteral("rtmp://") + bare;
    else                                 url = QStringLiteral("rtsp://") + bare;

    // ★ 主机为空（如 "rtsp://" 或只有前缀）也直接判失败
    if (bare.isEmpty() || bare == QStringLiteral("/")) {
        emit logMessage(QStringLiteral("[push] FAIL: empty host, url=%1").arg(streamUrl()));
        setPushStatus(QStringLiteral("未配置"));
        return;
    }

    emit logMessage(QStringLiteral("[push] url = %1").arg(url));
    pusher_ = std::make_unique<RtspPublisher>();

    // 推流日志 → 状态文本映射（切回主线程改成员）
    pusher_->setLogger([this](const QString& s) {
        QMetaObject::invokeMethod(this, [this, s] { emit logMessage(s); },
                                  Qt::QueuedConnection);
        QString st;
        if      (s.contains("FAIL"))              st = QStringLiteral("推流失败");
        else if (s.contains("write_frame error")) st = QStringLiteral("推流中断");
        else if (s.contains("streaming ->"))      st = QStringLiteral("推流中");
        else if (s.contains("stop streaming"))    st = QStringLiteral("已停止");
        if (!st.isEmpty()) setPushStatus(st);
    });

    pusher_->start(url, Config::W, Config::H, csd_.data(), int(csd_.size()));
}

/**
 * 有界停推流：2 秒内退出 → 回收；还卡在网络 I/O → 泄漏对象保命
 * （与 RtspPublisher::stop 的返回值契约配套）。
 */
void RecordingEngine::stopPush() {
    if (pusher_) {
        const bool clean = pusher_->stop();
        if (clean) {
            pusher_.reset();    // 线程已退出：正常回收
        } else {
            pusher_.release();  // 线程还卡在网络 I/O：泄漏对象保命
        }
    }
}
