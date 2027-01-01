#ifndef PREVIEWPROVIDER_H
#define PREVIEWPROVIDER_H

#include <QQuickImageProvider>
#include <QImage>
#include <QMutex>

/**
 * PreviewProvider —— 相机预览帧提供器。
 *
 * 作用：
 *   C++ 侧（RecordingEngine）把相机 YUV 转出的 QImage 通过 setImage()
 *   不断塞进来；QML 侧 Image 元素 source 填 "image://preview/<seq>"，
 *   每帧递增 seq 触发重新加载，requestImage() 返回最新一帧。
 *
 * 使用 QQuickImageProvider 显示：
 *   - 改动小：复用现有 Image 元素 + source 变化即可刷新；
 *   - 线程安全：requestImage 在 QML 渲染线程调用，setImage 在
 *     相机回调线程调用，用互斥锁保护单张 QImage 的读写。
 *
 * 性能说明：
 *   每帧都复制一次 QImage（provider 内部返回值传递），预览分辨率
 *   只有 640x480，开销可接受；高分辨率预览应改用 QVideoFrame 方案。
 */
class PreviewProvider : public QQuickImageProvider {
public:
    PreviewProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    /**
     * QML 渲染线程回调：取当前帧。
     * 若还没有任何帧（刚启动），返回一张 64x36 黑图占位，
     * 避免返回空 QImage 导致 Image 元素异常。
     */
    QImage requestImage(const QString&, QSize* size, const QSize&) override {
        QMutexLocker l(&m_);
        if (img_.isNull())
            img_ = QImage(64, 36, QImage::Format_RGB888);
        if (size) *size = img_.size();   // 告知 QML 图像真实尺寸
        return img_;                     // 值拷贝出锁后再返回
    }

    /** 相机/引擎线程调用：更新最新预览帧（拷贝进内部缓存）。 */
    void setImage(const QImage& im) {
        QMutexLocker l(&m_);
        img_ = im;
    }

private:
    QMutex m_;       // 保护 img_：set 相机线程 ↔ request 渲染线程
    QImage img_;     // 最新一帧预览
};

#endif // PREVIEWPROVIDER_H
