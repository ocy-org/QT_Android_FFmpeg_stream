#ifndef RECORDINGENGINE_H
#define RECORDINGENGINE_H

#include <QObject>
#include <QString>
#include <QImage>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>
#include "CameraController.h"     // StreamRec 版（带预览回调），不动
#include "VideoEncoder.h"
#include "SegmentMuxerManager.h"
#include "StorageManager.h"
#include "DvrSettings.h"
#include "RtspPublisher.h"        // ★ 已支持 RTSP + RTMP
#include "PreviewProvider.h"
#include "Config.h"

/**
 * RecordingEngine —— 录像引擎：装配相机/编码/分段/推流的核心状态机。
 *
 * 【状态机】IDLE → PREPARING（建编码器+相机，异步）→ DRIVING
 *           停止时短暂回到 PREPARING（收口中，按钮置灰）→ IDLE。
 *           QML 只读 statusText 属性驱动按钮文案/可用性。
 *
 * 【线程模型】
 *   主线程：Qt 信号槽、UI 交互、start/stop 入口；
 *   相机回调线程：onImage/onDisconnected（经 invokeMethod 切回主线程）；
 *   drain 线程：dequeueOutputBuffer → 分段落盘 + 推流 feed；
 *   teardown 线程：stop 的后台收口（看门狗 3 秒）。
 *   所有跨界数据用 atomic 标志（running_/stopping_/drainActive_），
 *   所有跨界事件用 QMetaObject::invokeMethod(QueuedConnection)。
 *
 * 【QML 接口】
 *   属性：statusText / streamUrl / streamProtocol / pushStatus / previewUrl
 *   槽：start / stop / lockCurrentSegment / refreshUi / setStreamUrl / setStreamProtocol
 */
class RecordingEngine : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString statusText      READ statusText      NOTIFY statusChanged)
    Q_PROPERTY(QString streamUrl       READ streamUrl  WRITE setStreamUrl  NOTIFY streamUrlChanged)
    Q_PROPERTY(QString streamProtocol  READ streamProtocol WRITE setStreamProtocol NOTIFY streamProtocolChanged)
    Q_PROPERTY(QString pushStatus      READ pushStatus     NOTIFY pushStatusChanged)
    Q_PROPERTY(QString previewUrl      READ previewUrl     NOTIFY previewUrlChanged)

public:
    explicit RecordingEngine(DvrSettings* settings, StorageManager* storage,
                             PreviewProvider* preview, QObject* parent = nullptr);
    ~RecordingEngine() override;          // 析构里兜底调 stop() 防泄漏

    enum State { Idle = 0, Preparing = 1, Driving = 2 };
    Q_ENUM(State)

    // ---- Q_PROPERTY 读取器（全部内联只读）----
    QString statusText() const { return statusText_; }
    QString streamUrl()  const { return settings_ ? settings_->streamUrl() : QString(); }
    QString streamProtocol() const {
        return settings_ ? settings_->streamProtocol() : QStringLiteral("RTSP");
    }
    QString pushStatus() const { return pushStatus_; }
    QString previewUrl() const { return previewUrl_; }

public slots:
    void start();                  // ★ drain 卡死残留时拒绝再次启动
    void stop();                   // 立即返回，收口在后台线程
    void lockCurrentSegment();     // 锁定当前段：IDR 到达 → 切段 → event/
    void refreshUi();              // QML 加载完成后重发全部属性信号刷初始值
    void setStreamUrl(const QString& url);        // 写设置 + 落盘 + 发信号
    void setStreamProtocol(const QString& p);

signals:
    void statusChanged(const QString& text);      // 状态机迁移
    void logMessage(const QString& msg);          // 日志（QML 显示框）
    void segmentFinished(const QString& name, qint64 durUs, qint64 bytes);  // 一段封口
    void onErrorOccurred(const QString& msg);
    void streamUrlChanged(const QString& url);
    void streamProtocolChanged(const QString& p);
    void pushStatusChanged(const QString& status);
    void previewUrlChanged(const QString& url);

private:
    void beginSession();     // 相机就绪后：建分段器 + 起 drain 线程
    void drainLoop();        // 编码输出 drain（独立线程，录像的主循环）
    void teardown();         // ★ 后台线程收口，带 3 秒看门狗
    void startPush();        // 收到 csd 后启动推流（一次录像只试一次）
    void stopPush();         // 有界停推流（2 秒超时则泄漏对象保命）
    void setPushStatus(const QString& s);
    void onPreviewImage(QImage img);
    void setState(int s);

    // ---- 外部组件（生命周期都在 main.cpp，这里只持指针）----
    DvrSettings*    settings_ = nullptr;
    StorageManager* storage_  = nullptr;
    PreviewProvider* preview_ = nullptr;

    // ---- 本引擎创建的组件 ----
    VideoEncoder encoder_;                          // 硬编码器
    std::unique_ptr<CameraController>     camera_;   // 相机
    std::unique_ptr<SegmentMuxerManager>  muxerMgr_; // 分段管理
    std::unique_ptr<RtspPublisher>        pusher_;   // 推流器

    // ---- 线程同步（跨线程全用原子量，不用锁）----
    std::atomic<bool> running_{false};     // drain 主循环开关
    std::atomic<bool> stopping_{false};    // 收口防重入（CAS 抢占）
    std::atomic<bool> drainActive_{false}; // ★ drain 线程存活标记（看门狗用）
    std::thread drain_;

    std::vector<uint8_t> csd_;   // SPS+PPS（推流 SDP/sequence header 用）
    bool pushTried_ = false;     // 推流只尝试一次（失败不再重试）

    // ---- 状态缓存（主线程读写）----
    QString statusText_  = QStringLiteral("IDLE");
    QString pushStatus_;
    QString previewUrl_  = QStringLiteral("image://preview/0");
    qint64  previewSeq_  = 0;    // URL 序号：每次+1 迫使 QML Image 重载
};

#endif // RECORDINGENGINE_H
