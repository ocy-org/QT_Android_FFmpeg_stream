#ifndef CAMERACONTROLLER_H
#define CAMERACONTROLLER_H

#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <android/native_window.h>
#include <QImage>
#include <QTransform>
#include <functional>
#include <QString>
#include <QDebug>
#include <vector>

/**
 * CameraController —— Android NDK camera2 封装（仅头文件实现）。
 *
 * 【总体流程】
 *   open() 编码Surface + 预览回调
 *     → findBackCamera      枚举相机，找后置，读 SENSOR_ORIENTATION
 *     → pickPreviewSize     从 HAL 支持列表中选 ≤640x480 的最大预览尺寸
 *     → AImageReader_new    建预览 YUV ImageReader（3 缓冲）
 *     → ACameraManager_openCamera 打开设备
 *     → createSession       建 capture session，带自动降级：
 *         ① 先试【双输出会话】RECORD(Surface→编码器) + PREVIEW(ImageReader)
 *         ② 若 setRepeating 失败（部分低端机 endConfigure 拒绝双流）
 *            → teardown 后重建【纯编码会话】，预览关闭但录像/推流照常
 *
 * 【线程模型】
 *   onImage / onDisconnected 等回调在相机自己的后台线程触发，
 *   不在 Qt 主线程 —— 所以回调里只做无 Qt 事件循环依赖的事，
 *   结果通过 std::function 回调（previewCb_/readyCb_）交出，
 *   由上层（RecordingEngine）负责切回主线程再碰 QML 相关对象。
 *
 * 【方向处理】
 *   像素不做旋转（编码流始终 1920x1080 横屏）；
 *   仅预览 QImage 按 SENSOR_ORIENTATION 旋转，让人看着是正的；
 *   录像方向由上层把 rotation 写入容器元数据。
 */
class CameraController {
public:
    using ReadyCb   = std::function<void(const QString& err)>;   // err 空=成功
    using PreviewCb = std::function<void(const QImage&)>;        // RGB 预览帧

    /** 析构：释放全部 NDK 资源（幂等，可重复调用）。 */
    ~CameraController() { close(); }

    /**
     * 打开相机并启动重复采集。
     * @param encTarget  编码器输入 Surface（VideoEncoder::create 返回的窗口）
     * @param cb         会话建立结果回调（相机线程触发！）
     * @param previewCb  传非空则创建预览流；传空则纯编码会话
     */
    void open(ANativeWindow* encTarget, ReadyCb cb, PreviewCb previewCb = nullptr)
    {
        readyCb_   = std::move(cb);
        previewCb_ = std::move(previewCb);
        target_    = encTarget;

        manager_ = ACameraManager_create();

        // ---- 1. 枚举相机：找后置，同时拿到朝向角和特性表 ----
        std::string backId;
        ACameraMetadata* md = nullptr;
        if (!findBackCamera(&backId, &rotation_, &md)) {
            notifyReady("no back camera");   // 没有后置相机（如模拟器）
            return;
        }

        // ---- 2. 从 HAL 支持的尺寸里挑预览分辨率 ----
        pickPreviewSize(md);
        ACameraMetadata_free(md);            // 特性表用完即释放

        // ---- 3. 预览 ImageReader：YUV_420_888，3 个缓冲防丢帧 ----
        if (previewCb_) {
            if (AImageReader_new(previewW_, previewH_, AIMAGE_FORMAT_YUV_420_888,
                                 3, &reader_) != AMEDIA_OK) {
                notifyReady("AImageReader_new failed");
                return;
            }
            // 注册"有新帧"监听（静态成员函数转 this）
            AImageReader_ImageListener lis{this, &CameraController::onImage};
            AImageReader_setImageListener(reader_, &lis);
            AImageReader_getWindow(reader_, &previewWin_);  // 拿可送入 session 的窗口
        }

        // ---- 4. 设备级回调：断连/错误统一走 notifyReady 报告 ----
        deviceCb_.context       = this;
        deviceCb_.onDisconnected = &CameraController::onDisconnected;
        deviceCb_.onError        = &CameraController::onDeviceError;

        // ---- 5. 异步打开相机 ----
        camera_status_t st = ACameraManager_openCamera(manager_, backId.c_str(),
                                                       &deviceCb_, &device_);
        if (st != ACAMERA_OK) {
            notifyReady("openCamera failed");   // 常见：权限未授或被占用
            return;
        }

        createSession();   // 打开成功后建会话（含降级逻辑）
    }

    /**
     * 关闭并释放全部资源。顺序原则：
     * 先 session → request → output target → output → container
     * → device → manager → reader，与创建顺序相反；全部判空，幂等。
     */
    void close() {
        if (session_)  { ACameraCaptureSession_close(session_);            session_  = nullptr; }
        if (request_)  { ACaptureRequest_free(request_);                   request_  = nullptr; }
        if (pvRequest_){ ACaptureRequest_free(pvRequest_);                 pvRequest_= nullptr; }
        if (outTarget_){ ACameraOutputTarget_free(outTarget_);             outTarget_= nullptr; }
        if (pvTarget_) { ACameraOutputTarget_free(pvTarget_);              pvTarget_ = nullptr; }
        if (output_)   { ACaptureSessionOutput_free(output_);              output_   = nullptr; }
        if (pvOutput_) { ACaptureSessionOutput_free(pvOutput_);            pvOutput_ = nullptr; }
        if (container_){ ACaptureSessionOutputContainer_free(container_);  container_= nullptr; }
        if (device_)   { ACameraDevice_close(device_);                     device_   = nullptr; }
        if (manager_)  { ACameraManager_delete(manager_);                  manager_  = nullptr; }
        if (reader_)   { AImageReader_delete(reader_);                     reader_   = nullptr; }

        // 复位状态，允许 close 后再次 open（重开相机场景）
        notified_     = false;
        target_       = nullptr;
        previewWin_   = nullptr;
        readyCb_      = nullptr;
    }

    // ---- 供上层读取的运行参数 ----
    int  rotation()       const { return rotation_; }        // 传感器朝向角
    int  previewW()       const { return previewW_; }
    int  previewH()       const { return previewH_; }
    bool previewEnabled() const { return previewEnabled_; }  // false=已降级

private:
    // ================== 相机线程回调（static，转 this） ==================

    static void onDisconnected(void* ctx, ACameraDevice*) {
        // 设备被系统/其它应用抢占：向上报告，上层决定是否重开
        static_cast<CameraController*>(ctx)->notifyReady("camera disconnected");
    }
    static void onDeviceError(void* ctx, ACameraDevice*, int err) {
        static_cast<CameraController*>(ctx)->notifyReady(
            "camera error " + QString::number(err));
    }
    static void onSessionClosed(void*, ACameraCaptureSession*) {}
    static void onSessionActive(void*, ACameraCaptureSession*) {}
    static void onSessionReady (void*, ACameraCaptureSession*) {}

    /**
     * 预览帧到达（相机线程）：
     * acquireLatestImage —— 只取最新帧，丢弃积压帧（预览要低延迟，
     * 不逐帧处理）→ YUV→RGB → 按传感器角旋转 → 交给上层回调。
     */
    static void onImage(void* ctx, AImageReader* reader) {
        auto* self = static_cast<CameraController*>(ctx);
        AImage* img = nullptr;
        if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK)
            return;                       // 无可用帧，静默跳过
        QImage q = yuvToRgb(img, self->previewW_, self->previewH_);
        AImage_delete(img);               // ★ 必须归还缓冲，否则 3 个缓冲耗尽后不再出帧
        if (!q.isNull() && self->rotation_ != 0)
            q = q.transformed(QTransform().rotate(self->rotation_));  // 转正方向
        if (!q.isNull() && self->previewCb_)
            self->previewCb_(q);
    }

    // ================== YUV_420_888 → RGB888 ==================

    /**
     * 手写色彩转换（不用 libyuv，减少依赖）。
     * 关键点：
     * - Y/U/V 三平面的 data/rowStride/pixelStride 全部从 AImage 读取，
     *   不能假设连续排布（各厂商内存布局差异大）；
     * - BT.601 有限范围公式：Y-16、UV-128，再 qBound 饱和处理；
     * - U/V 按 (x>>1)/(y>>1) 下采样读取，兼容半分辨率平面。
     */
    static QImage yuvToRgb(AImage* img, int w, int h) {
        uint8_t *yp=nullptr,*up=nullptr,*vp=nullptr;
        int yl=0,ypx=0,ul=0,upx=0,vl=0,vpx=0;
        // Y 平面：数据指针、行跨距、像素跨距
        if (AImage_getPlaneData      (img,0,&yp,&yl)  != AMEDIA_OK) return QImage();
        if (AImage_getPlaneRowStride (img,0,&yl)      != AMEDIA_OK) return QImage();
        if (AImage_getPlanePixelStride(img,0,&ypx)    != AMEDIA_OK) return QImage();
        // U 平面
        if (AImage_getPlaneData      (img,1,&up,&ul)  != AMEDIA_OK) return QImage();
        if (AImage_getPlaneRowStride (img,1,&ul)      != AMEDIA_OK) return QImage();
        if (AImage_getPlanePixelStride(img,1,&upx)    != AMEDIA_OK) return QImage();
        // V 平面
        if (AImage_getPlaneData      (img,2,&vp,&vl)  != AMEDIA_OK) return QImage();
        if (AImage_getPlaneRowStride (img,2,&vl)      != AMEDIA_OK) return QImage();
        if (AImage_getPlanePixelStride(img,2,&vpx)    != AMEDIA_OK) return QImage();

        QImage out(w, h, QImage::Format_RGB888);
        for (int y = 0; y < h; ++y) {
            const uint8_t* yrow = yp  +  y      * yl;   // Y 逐行
            const uint8_t* urow = up  + (y>>1)  * ul;   // U/V 每 2 行取 1 行
            const uint8_t* vrow = vp  + (y>>1)  * vl;
            uint8_t* dst = out.bits() + y * out.bytesPerLine();
            for (int x = 0; x < w; ++x) {
                const int Y = yrow[x*ypx]     - 16;     // 有限范围 → 归零
                const int U = urow[(x>>1)*upx]- 128;
                const int V = vrow[(x>>1)*vpx]- 128;
                // BT.601：R = 1.164(Y)+1.596(V)，G/B 同理，定点化(<<8)
                int R = (298*Y + 409*V           + 128) >> 8;
                int G = (298*Y - 100*U - 208*V   + 128) >> 8;
                int B = (298*Y + 516*U           + 128) >> 8;
                dst[x*3+0] = static_cast<uint8_t>(qBound(0, R, 255));
                dst[x*3+1] = static_cast<uint8_t>(qBound(0, G, 255));
                dst[x*3+2] = static_cast<uint8_t>(qBound(0, B, 255));
            }
        }
        return out;
    }

    // ================== 设备能力探测 ==================

    /**
     * 枚举所有相机，找第一个后置（LENS_FACING_BACK）；
     * 顺带读出 SENSOR_ORIENTATION（预览旋转、录像元数据都要用）。
     * 命中时把特性表 *outMd 所有权移交给调用方（调用方负责 free）。
     */
    bool findBackCamera(std::string* outId, int* sensorRotation, ACameraMetadata** outMd) {
        ACameraIdList* ids = nullptr;
        if (ACameraManager_getCameraIdList(manager_, &ids) != ACAMERA_OK)
            return false;
        bool found = false;
        for (int i = 0; i < ids->numCameras && !found; ++i) {
            ACameraMetadata* md = nullptr;
            if (ACameraManager_getCameraCharacteristics(manager_, ids->cameraIds[i], &md) != ACAMERA_OK)
                continue;                       // 单个读失败不影响其它相机
            ACameraMetadata_const_entry e{};
            if (ACameraMetadata_getConstEntry(md, ACAMERA_LENS_FACING, &e) == ACAMERA_OK
                && e.count > 0 && e.data.u8[0] == ACAMERA_LENS_FACING_BACK) {
                *outId = ids->cameraIds[i];
                // 读传感器安装角度（0/90/180/270）
                ACameraMetadata_const_entry so{};
                *sensorRotation = 0;
                if (ACameraMetadata_getConstEntry(md, ACAMERA_SENSOR_ORIENTATION, &so) == ACAMERA_OK
                    && so.count > 0)
                    *sensorRotation = static_cast<int>(so.data.i32[0]);
                *outMd = md;                    // 所有权移交调用方
                found = true;
                break;
            }
            ACameraMetadata_free(md);           // 未命中的特性表就地释放
        }
        ACameraManager_deleteCameraIdList(ids);
        return found;
    }

    /**
     * 预览尺寸选择：在 HAL 支持的 YUV_420_888 输出尺寸中，
     * 选 ≤640x480 的最大面积者。预览只走 QImage 转换，分辨率
     * 保守可保证 UI 流畅；录像分辨率与预览无关（走编码器流）。
     * 流配置项格式：{format, width, height, input?}，步长 4。
     */
    void pickPreviewSize(ACameraMetadata* md) {
        previewW_ = 640; previewH_ = 480;       // 缺省兜底
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(md, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) != ACAMERA_OK)
            return;
        long best = -1;
        for (int i = 0; i + 3 < e.count; i += 4) {
            const int32_t fmt   = e.data.i32[i + 0];
            const int32_t w     = e.data.i32[i + 1];
            const int32_t h     = e.data.i32[i + 2];
            const int32_t inOut = e.data.i32[i + 3];    // 0=输出
            if (fmt != AIMAGE_FORMAT_YUV_420_888 || inOut != 0) continue;
            if (w > 640 || h > 480) continue;            // 上限约束
            const long area = (long)w * h;
            if (area > best) { best = area; previewW_ = w; previewH_ = h; }
        }
        qDebug() << "preview size picked:" << previewW_ << "x" << previewH_;
    }

    // ================== 会话构建（带降级） ==================

    /**
     * 两级策略：
     * ① 双输出：RECORD(Surface→VPU 编码) + PREVIEW(ImageReader)，
     *    setRepeating 失败即视为 HAL 拒绝双流（endConfigure -22）；
     * ② 降级：只保留编码流，预览关闭（previewEnabled_=false），
     *    录像/推流不受影响 —— 功能优先于预览。
     */
    void createSession() {
        if (buildContainer(true) && runSession(true)) {      // 先试双输出
            startRepeating(true);
            if (!failed_) { previewEnabled_ = true; notifyReady(""); return; }
            // 双输出被拒 → 拆干净后降级重试
            qWarning() << "dual-stream rejected, fallback to encoder-only";
            teardownSession();
            failed_ = false;
        }
        if (buildContainer(false) && runSession(false)) {    // 纯编码会话
            startRepeating(false);
            previewEnabled_ = false;
        }
        notifyReady(failed_ ? "session setup failed" : "");
    }

    /** 组装输出容器：编码器 Surface 必加；预览窗口按需追加。 */
    bool buildContainer(bool withPreview) {
        ACaptureSessionOutput* out = nullptr;
        if (ACaptureSessionOutput_create(target_, &out) != ACAMERA_OK) { failed_ = true; return false; }
        output_ = out;
        if (ACaptureSessionOutputContainer_create(&container_) != ACAMERA_OK) { failed_ = true; return false; }
        ACaptureSessionOutputContainer_add(container_, out);
        if (withPreview && previewWin_) {
            ACaptureSessionOutput* pout = nullptr;
            if (ACaptureSessionOutput_create(previewWin_, &pout) == ACAMERA_OK) {
                pvOutput_ = pout;
                ACaptureSessionOutputContainer_add(container_, pout);
            }
        }
        return true;
    }

    /** 用容器创建 capture session（参数 bool 预留区分用途）。 */
    bool runSession(bool) {
        sessionCb_.context  = this;
        sessionCb_.onClosed = &CameraController::onSessionClosed;
        sessionCb_.onReady  = &CameraController::onSessionReady;
        sessionCb_.onActive = &CameraController::onSessionActive;
        camera_status_t st = ACameraDevice_createCaptureSession(device_, container_, &sessionCb_, &session_);
        if (st != ACAMERA_OK) { failed_ = true; return false; }
        return true;
    }

    /**
     * 构建重复请求并下发：
     * 请求1：TEMPLATE_RECORD → 编码器 Surface（VPU 硬编直通）
     * 请求2：TEMPLATE_PREVIEW → ImageReader（预览），可选
     * setRepeating 返回错误 = 双流被 HAL 拒绝 → 置 failed_ 触发降级。
     */
    void startRepeating(bool withPreview) {
        // ---- 请求1：RECORD → 编码 Surface ----
        camera_status_t st = ACameraDevice_createCaptureRequest(device_, TEMPLATE_RECORD, &request_);
        if (st != ACAMERA_OK || !request_) { failed_ = true; return; }

        ACameraOutputTarget* t = nullptr;
        st = ACameraOutputTarget_create(target_, &t);
        if (st != ACAMERA_OK || !t) { failed_ = true; return; }
        outTarget_ = t;
        ACaptureRequest_addTarget(request_, t);

        // ---- 请求2：PREVIEW → ImageReader ----
        if (withPreview && previewWin_) {
            if (ACameraDevice_createCaptureRequest(device_, TEMPLATE_PREVIEW, &pvRequest_) == ACAMERA_OK
                && pvRequest_) {
                ACameraOutputTarget* pt = nullptr;
                if (ACameraOutputTarget_create(previewWin_, &pt) == ACAMERA_OK) {
                    pvTarget_ = pt;
                    ACaptureRequest_addTarget(pvRequest_, pt);
                }
            }
        }

        // 双请求一起下发；只有单请求时传 1 个
        if (pvRequest_) {
            ACaptureRequest* reqs[2] = { request_, pvRequest_ };
            st = ACameraCaptureSession_setRepeatingRequest(session_, nullptr, 2, reqs, nullptr);
        } else {
            st = ACameraCaptureSession_setRepeatingRequest(session_, nullptr, 1, &request_, nullptr);
        }
        if (st != ACAMERA_OK) failed_ = true;   // ★ endConfigure 被拒会在这里返回错误
    }

    /** 降级前拆除半成品会话（与 close 类似但不动 device/manager/reader）。 */
    void teardownSession() {
        if (session_)  { ACameraCaptureSession_close(session_);            session_  = nullptr; }
        if (request_)  { ACaptureRequest_free(request_);                   request_  = nullptr; }
        if (pvRequest_){ ACaptureRequest_free(pvRequest_);                 pvRequest_= nullptr; }
        if (outTarget_){ ACameraOutputTarget_free(outTarget_);             outTarget_= nullptr; }
        if (pvTarget_) { ACameraOutputTarget_free(pvTarget_);              pvTarget_ = nullptr; }
        if (output_)   { ACaptureSessionOutput_free(output_);              output_   = nullptr; }
        if (pvOutput_) { ACaptureSessionOutput_free(pvOutput_);            pvOutput_ = nullptr; }
        if (container_){ ACaptureSessionOutputContainer_free(container_);  container_= nullptr; }
    }

    /**
     * 结果上报去重：无论 openCamera / session 哪一步失败，
     * readyCb 只回调一次（notified_ 门闩），上层据此决定 UI 状态。
     */
    void notifyReady(const QString& err) {
        if (notified_) return;
        notified_ = true;
        if (readyCb_) readyCb_(err);
    }

    // ================== 成员（NDK 句柄，全部持有所属权） ==================
    ANativeWindow*            target_     = nullptr;  // 编码器输入窗口
    ACameraManager*           manager_    = nullptr;
    ACameraDevice*            device_     = nullptr;
    ACameraCaptureSession*    session_    = nullptr;
    ACaptureRequest*          request_    = nullptr;  // RECORD 请求
    ACaptureRequest*          pvRequest_  = nullptr;  // PREVIEW 请求（可空）
    ACameraOutputTarget*      outTarget_  = nullptr;  // 编码器输出目标
    ACaptureSessionOutput*    output_     = nullptr;
    ACaptureSessionOutputContainer* container_ = nullptr;
    AImageReader*             reader_     = nullptr;  // 预览 YUV 读取器
    ANativeWindow*            previewWin_ = nullptr;
    ACameraOutputTarget*      pvTarget_   = nullptr;
    ACaptureSessionOutput*    pvOutput_   = nullptr;
    ACameraDevice_StateCallbacks        deviceCb_{};
    ACameraCaptureSession_stateCallbacks sessionCb_{};
    ReadyCb    readyCb_;        // 会话就绪/失败回调（相机线程触发）
    PreviewCb  previewCb_;      // RGB 预览帧回调（相机线程触发）
    bool notified_       = false;   // readyCb 已触发过（防重复）
    bool failed_         = false;   // 本轮构建是否失败
    bool previewEnabled_ = false;   // false=已降级为纯编码
    int  rotation_       = 0;       // 传感器朝向角
    int  previewW_ = 640, previewH_ = 480;
};

#endif // CAMERACONTROLLER_H
