#ifndef STORAGEMANAGER_H
#define STORAGEMANAGER_H

// =====================================================================
// 存储：normal/（普通段） event/（锁定段）；环形覆盖 + 剩余空间查询
// =====================================================================

#include <QDir>
#include <QFileInfo>
#include <QDateTime>
#include <QStorageInfo>
#include <algorithm>

/**
 * StorageManager —— 存储管理。
 *
 * 目录布局：
 *   <root>/normal/rec_YYYYMMDD_hhmmss.mp4   普通段（可被环形覆盖删除）
 *   <root>/event/event_YYYYMMDD_hhmmss.mp4  锁定段（永不自动删除）
 *
 * 环形覆盖策略：
 *   只删 normal/ 里最旧的文件，直到剩余空间 >= KEEP_FREE_MB；
 *   event/ 完全豁免 —— 用户锁定的证据视频必须可靠保留。
 */
class StorageManager {
public:
    /** 构造即建目录（幂等），保证后续 open muxer 不会因目录缺失失败。 */
    explicit StorageManager(const QString& root) : root_(root) {
        QDir().mkpath(root_ + "/normal");
        QDir().mkpath(root_ + "/event");
    }

    /**
     * 生成新段路径。
     * @param event  true=event/ 下 event_ 前缀；false=normal/ 下 rec_ 前缀
     * 命名规则统一带前缀：回放列表扫描两个目录，一眼可辨来源；
     * 秒级时间戳命名，同秒开两段会撞名（实际不会发生：切段≥数秒间隔）。
     */
    QString newSegmentPath(bool event) const {
        const QString dir    = event ? QStringLiteral("event")  : QStringLiteral("normal");
        const QString prefix = event ? QStringLiteral("event_") : QStringLiteral("rec_");
        const QString ts = QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss");
        return QString("%1/%2/%3%4.mp4").arg(root_, dir, prefix, ts);
    }

    /**
     * 普通段 → 锁定段：移入 event/ 并把 rec_ 前缀改成 event_。
     * 当前主链路（finishCurrent 内联 rename）不经过它，
     * 作为独立 API 保留（外部手动锁档/工具脚本复用）。
     */
    bool lockSegment(const QString& normalPath) const {
        QFileInfo fi(normalPath);
        const QString name = fi.fileName().startsWith("rec_")
                             ? "event_" + fi.fileName().mid(4)   // rec_xxx → event_xxx
                             : "event_" + fi.fileName();         // 其它名字兜底
        return QDir().rename(normalPath, root_ + "/event/" + name);
    }

    /**
     * 环形覆盖（水位线清理）：
     * 1) 只取 normal/ 文件（event/ 豁免）；
     * 2) 按修改时间升序（最旧在前）；
     * 3) 逐个删除直到剩余空间达标；文件删完仍不够就停止（保护：不误删）。
     * 注意：QStorageInfo 是实时查询，删除一轮后再查，避免用陈旧值死循环。
     */
    void enforceWatermark(qint64 keepFreeMb) const {
        auto files = listFiles("normal");
        std::sort(files.begin(), files.end(),
                  [](const QFileInfo& a, const QFileInfo& b) {
                      return a.lastModified() < b.lastModified();   // 最旧优先
                  });
        while (freeMb() < keepFreeMb && !files.isEmpty()) {
            QFile::remove(files.takeFirst().absoluteFilePath());
        }
    }

    /** 列出指定子目录的 mp4 文件（回放页扫描用的底层接口）。 */
    QList<QFileInfo> listFiles(const QString& dir) const {
        return QDir(root_ + "/" + dir)
               .entryInfoList({"*.mp4"}, QDir::Files, QDir::Name);
    }

    /** 剩余可用空间（MB），实时查询。 */
    qint64 freeMb() const {
        return QStorageInfo(root_).bytesAvailable() / (1024 * 1024);
    }

private:
    QString root_;   // records 根目录（normal/ event/ 的父目录）
};

#endif // STORAGEMANAGER_H
