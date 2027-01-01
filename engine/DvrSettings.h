#ifndef DVRSETTINGS_H
#define DVRSETTINGS_H

// =====================================================================
// 运行期可写配置（JSON落盘）：改设置 → 立即保存 → 断电/重启不丢
// =====================================================================

#include <QJsonObject>
#include <QJsonDocument>
#include <QFile>
#include <QString>
#include <QDebug>

/**
 * DvrSettings —— 运行期用户配置。
 *
 * 与 Config.h 的分工：
 *   Config   = 编译期常量（分辨率/帧率/码率等，硬件格式相关不变量）；
 *   DvrSettings = 运行期可变项（推流地址/协议），存 JSON，即改即存。
 *
 * 持久化策略：每次 setter 都立即全量写盘（WriteOnly|Truncate）。
 * 配置项极少（2 个键），全量重写成本可忽略；换来的是无需手动
 * save()、断电必落盘的简单正确性。
 *
 * 注意：非 Q_OBJECT 纯 C++ 类，由 RecordingEngine 以 Q_PROPERTY
 * 包装暴露给 QML（streamUrl/streamProtocol 的读写都转发到这里）。
 */
class DvrSettings {
public:
    /** 构造即加载；文件不存在/损坏时保持空 JSON，用默认值兜底。 */
    explicit DvrSettings(const QString& path) : path_(path) {
        load();
    }

    // ---- 流媒体服务器 ----
    // 存储格式：不带协议前缀的 host:port/path（如 192.168.10.8:8554/live）。
    // 前缀由推流时按 streamProtocol 动态拼接——这样切换 RTSP/RTMP
    // 不需要改地址本身。
    QString streamUrl() const { return j_[QStringLiteral("streamUrl")].toString(); }
    void setStreamUrl(const QString& url) {
        j_[QStringLiteral("streamUrl")] = url.trimmed();   // 去首尾空白防手输失误
        save();
    }

    // ---- 推流协议（"RTSP" / "RTMP"，默认 RTSP）----
    QString streamProtocol() const {
        return j_[QStringLiteral("streamProtocol")].toString(QStringLiteral("RTSP"));
    }
    void setStreamProtocol(const QString& p) {
        j_[QStringLiteral("streamProtocol")] = p;
        save();
    }

private:
    /** 启动时从 JSON 文件读入；失败（首启/损坏）静默用默认值。 */
    void load() {
        QFile f(path_);
        if (f.open(QIODevice::ReadOnly)) {
            j_ = QJsonDocument::fromJson(f.readAll()).object();
            qWarning() << "[settings] loaded" << path_;
        }
    }

    /** 全量写盘；失败仅告警（设置丢失但不崩溃）。 */
    void save() const {
        QFile f(path_);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            f.write(QJsonDocument(j_).toJson());
        else
            qWarning() << "[settings] SAVE FAILED" << path_;
    }

    QString   path_;   // settings.json 绝对路径（main.cpp 传入）
    QJsonObject j_;    // 内存中的配置对象（load 载入 / save 写回）
};

#endif // DVRSETTINGS_H
