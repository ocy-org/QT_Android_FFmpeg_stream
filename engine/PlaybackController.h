#ifndef PLAYBACKCONTROLLER_H
#define PLAYBACKCONTROLLER_H

// 回放页支撑：列出 records/normal 与 records/event 下的 mp4、删除指定视频。

#include <QObject>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileInfoList>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QStringList>
#include <algorithm>

/**
 * PlaybackController —— 回放页的数据源（注入 QML 名 "Playback"）。
 *
 * 提供两个 Q_INVOKABLE：
 *   list()   → 合并扫描 normal/ + event/，按修改时间倒序的模型数组；
 *   remove() → 删除指定视频（QML 列表"删除"按钮调用）。
 *
 * 模型字段约定（QML delegate 按此渲染）：
 *   name       文件名（rec_*.mp4 / event_*.mp4，一眼可辨锁定段）
 *   path       绝对路径（删除用）
 *   url        file:// URL（VideoPlayer.open 用）
 *   sizeMB     大小字符串
 *   modified   "MM-dd hh:mm" 显示串
 *   modifiedMs 排序用的毫秒时间戳（不直接显示）
 *   locked     true=event/ 锁定段（QML 显示 🔒）
 */
class PlaybackController : public QObject {
    Q_OBJECT
public:
    explicit PlaybackController(const QString& dir, QObject* parent = nullptr)
        : QObject(parent), dir_(dir) {}

    /**
     * 列出全部视频。先扫 normal 再扫 event，最后统一按修改时间
     * 倒序——所以最新段（无论普通还是锁定）都排在列表最前。
     */
    Q_INVOKABLE QVariantList list() {
        QVariantList out;
        scanSubdir(QStringLiteral("normal"), false, out);   // 普通段 locked=false
        scanSubdir(QStringLiteral("event"),  true,  out);   // 锁定段 locked=true

        // 按修改时间倒序（最新在前）
        std::sort(out.begin(), out.end(),
                  [](const QVariant& a, const QVariant& b) {
                      return a.toMap()["modifiedMs"].toLongLong()
                           > b.toMap()["modifiedMs"].toLongLong();
                  });
        return out;
    }

    /** 删除视频：先查存在再删，返回是否成功（失败时 QML 可提示）。 */
    Q_INVOKABLE bool remove(const QString& path) {
        QFile f(path);
        if (!f.exists()) return false;
        return f.remove();
    }

private:
    /**
     * 扫描一个子目录，把所有 mp4 追加到 out。
     * locked 参数按目录语义传入：event/ 里的一切都是锁定段。
     * 目录不存在（尚未产生任何锁定段）时静默返回。
     */
    void scanSubdir(const QString& sub, bool locked, QVariantList& out) {
        QDir d(dir_ + QStringLiteral("/") + sub);
        if (!d.exists()) return;
        const QFileInfoList infos = d.entryInfoList(
            QStringList() << "*.mp4", QDir::Files);
        for (const QFileInfo& fi : infos) {
            out.append(QVariantMap{
                { "name",       fi.fileName() },
                { "path",       fi.absoluteFilePath() },
                { "url",        QUrl::fromLocalFile(fi.absoluteFilePath()).toString() },
                { "sizeMB",     QString::number(fi.size() / 1048576.0, 'f', 1) },
                { "modified",   fi.lastModified().toString("MM-dd hh:mm") },
                { "modifiedMs", fi.lastModified().toMSecsSinceEpoch() },
                { "locked",     locked }
            });
        }
    }

    QString dir_;   // records 根目录（main.cpp 传入 dataDir + "/records"）
};

#endif // PLAYBACKCONTROLLER_H
