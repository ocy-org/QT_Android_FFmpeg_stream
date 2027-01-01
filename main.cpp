// 装配顺序（依赖关系决定）：
//   settings.json / records 目录 → DvrSettings → StorageManager
//   → PreviewProvider → RecordingEngine(依赖前三者)
//   → PlaybackController → QML engine → 注册上下文属性/类型
//   → 权限申请 → load QML → refreshUi 刷初始状态 → exec
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QtQml>
#include <QStandardPaths>
#include <QDir>
#include <QPermissions>
#include <QDebug>

#include "engine/RecordingEngine.h"
#include "engine/DvrSettings.h"
#include "engine/StorageManager.h"
#include "engine/PreviewProvider.h"
#include "engine/PlaybackController.h"
#include "engine/VideoPlayer.h"

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    qInfo() << "### main: app created";

    // ---------- 数据目录 ----------
    // AppDataLocation = Android app 私有目录 files/ 下；
    const QString dataDir = QStandardPaths::writableLocation(
                                QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir + "/records/normal");
    QDir().mkpath(dataDir + "/records/event");

    // ---------- 按真实构造函数创建各组件 ----------
    DvrSettings settings(dataDir + "/settings.json");   // 运行期配置（JSON 落盘）
    StorageManager storage(dataDir + "/records");       // 环形存储管理

    auto* preview = new PreviewProvider();              // 预览帧提供器
        // parent 到 app，防泄漏

    // RecordingEngine：核心状态机，依赖配置/存储/预览三组件
    RecordingEngine recEngine(&settings, &storage, preview, &app);
    PlaybackController playback(dataDir + "/records", &app);  // 文件列表/删除
    qInfo() << "### main: core objects created";

    // ---------- QML 引擎（必须跨过整个 exec 生命周期） ----------
    QQmlApplicationEngine engine(&app);
    qInfo() << "### main: engine created";

    // 预览 provider 注册：QML 里用 image://preview/<seq> 访问
    engine.addImageProvider(QStringLiteral("preview"), preview);

    // 双名字都注册，避免和 Main.qml 里实际用的名字对不上
    // （RecEngine = QML 主用名；recordingEngine = 兼容别名）
    engine.rootContext()->setContextProperty(QStringLiteral("RecEngine"), &recEngine);
    engine.rootContext()->setContextProperty(QStringLiteral("recordingEngine"), &recEngine);
    engine.rootContext()->setContextProperty(QStringLiteral("Playback"), &playback);
    engine.rootContext()->setContextProperty(QStringLiteral("playbackController"), &playback);
    qInfo() << "### main: context properties set";

    // ---------- 播放器类型注册 ----------
    // VideoPlayer 是 QML 元素（有属性/方法/信号），必须 qmlRegisterType
    // 而不是 contextProperty；QML 侧 import DvrPlayer 1.0 后使用。
    qmlRegisterType<VideoPlayer>("DvrPlayer", 1, 0, "VideoPlayer");
    qInfo() << "### main: VideoPlayer registered";

    // ---------- 相机权限 ----------
    // Qt6.5+ 的跨平台权限 API；Undetermined 时异步申请（Android 弹系统框），
    // 结果由 CameraController.openCamera 的成败兜底（失败会 notifyReady 报错）。
    switch (app.checkPermission(QCameraPermission())) {
    case Qt::PermissionStatus::Granted:
        qInfo() << "### main: camera permission granted";
        break;
    case Qt::PermissionStatus::Undetermined:
        app.requestPermission(QCameraPermission(), &app,
                              [](const QPermission &) {});
        break;
    default:
        qWarning() << "### main: camera permission NOT granted";
        break;
    }

    // ---------- 加载 QML ----------
    const QUrl url(QStringLiteral("qrc:/qt/qml/StreamRec/Main.qml"));
    // objectCreated：obj 为空 = QML 加载失败（语法/缺失类型）→ 退出码 -1
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreated, &app,
        [url](QObject *obj, const QUrl &objUrl) {
            if (!obj) {
                qInfo() << "### main: QML LOAD FAILED at" << objUrl;
                QCoreApplication::exit(-1);
                return;
            }
            qInfo() << "### main: QML loaded OK";
        }, Qt::QueuedConnection);
    engine.load(url);
    qInfo() << "### main: engine.load returned";

    // QML 就绪后刷一次 UI 状态（把 settings 里保存的
    // 推流地址/协议等同步到 QML 控件初始值）
    recEngine.refreshUi();
    qInfo() << "### main: entering exec loop";

    return app.exec();
}
