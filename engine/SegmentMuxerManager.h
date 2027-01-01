#ifndef SEGMENTMUXERMANAGER_H
#define SEGMENTMUXERMANAGER_H

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <atomic>
#include <memory>
#include <functional>
#include <QString>
#include <QFile>
#include "SegmentMuxer.h"
#include "StorageManager.h"
#include "Config.h"

/**
 * SegmentMuxerManager —— 分段管理器。
 *
 * 【设计思想】
 *   编码器（AMediaCodec）一旦启动就永不停止——中途 stop/start 硬编
 *   器会产生黑帧、丢 GOP、且耗时（约 200ms+）。
 *   因此换 muxer 不换编码器：编码数据流持续到来，只在**IDR 关键帧
 *   边界**做 muxer 切换，切换延迟 = 0（新段从关键帧起写，天然完整）。
 *
 * 【切换触发条件】（都必须 isKey == true 才真正切，非关键帧处不切）：
 *   ① 周期切换：当前段时长 >= Config::SEGMENT_DURATION_US（60s）；
 *   ② 锁档切换：requestLock() 被调用 → 下一个 IDR 到达时立即切，
 *      切下的段移入 event/ 目录并带 event_ 前缀（锁定段）。
 *
 * 【线程模型】
 *   write() 由编码输出线程调用；requestLock() 由 Qt 主线程（UI按钮）
 *   调用。跨线程的"请求"只能用原子标志传递——所以 pendingRotate_ /
 *   pendingLock_ 都是 std::atomic<bool>，用 exchange(false) 做
 *   "消费一次"语义（读了就清零，不会重复触发）。
 */
class SegmentMuxerManager {
public:
    /** 段封口回调：参数=文件绝对路径、时长(us)、字节数。
     *  上层（RecordingEngine）用它发 segmentFinished 信号 → QML 刷列表。 */
    using FinishedCb = std::function<void(const QString& file, qint64 durUs, qint64 bytes)>;

    SegmentMuxerManager(StorageManager& s, FinishedCb cb)
        : storage_(s), cb_(std::move(cb)) {}

    /** 编码器启动后调用一次，把编码器句柄注入（csd 提取要用）。 */
    void attach(AMediaCodec* codec) { codec_ = codec; }

    /** 当前正在写入的文件路径（给上层显示/调试用）。 */
    QString currentFilePath() const {
        return current_ ? current_->filePath() : QString();
    }

    /** 录像开始时打开第一段（编码器第一帧 IDR 到来前就建好 muxer）。 */
    void openFirstSegment() { openSegment(); }

    /**
     * 锁档请求（UI 线程调用）：
     * - pendingRotate_：触发"切一段"（与周期切换共用同一机制）；
     * - pendingLock_  ：让 finishCurrent() 知道这次切换是因为锁档，
     *   切下的文件要走 normal→event 的改名移动。
     * 两个标志必须都置：只置 pendingLock_ 不会切段；只置 rotate
     * 则段照常落 normal/（这正是之前锁档失效的 bug 根源）。
     */
    void requestLock() {
        pendingRotate_ = true;   // 触发切段（IDR 边界）
        pendingLock_   = true;   // 让 finishCurrent 认得这是锁档切段
    }

    /**
     * 编码数据入口（编码输出线程，每帧调用）。
     * 流程：更新段计时 → 判断是否切换 → 把帧写给当前 muxer。
     */
    void write(const uint8_t* data, const AMediaCodecBufferInfo& info) {
        if (!current_ || !current_->isStarted()) return;   // 无活跃段直接丢弃

        // 第一帧到来时作为本段时间起点（PTS 是微秒时间基）
        if (segStartUs_ < 0) segStartUs_ = info.presentationTimeUs;
        lastPtsUs_ = info.presentationTimeUs;

        // 关键帧判断：编码器输出 buffer flag
        const bool isKey = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;
        const qint64 segDur = lastPtsUs_ - segStartUs_;
        const bool due = segDur >= Config::SEGMENT_DURATION_US;   // 60s 到期

        // ★ 只在 IDR 边界切：due 到期 或 请求切换（rotate/lock）。
        //   exchange(false) = 一次性消费标志，避免重复切换。
        if (isKey && (due || pendingRotate_.exchange(false))) {
            finishCurrent(segDur);       // 封旧段（含锁档改名）
            openSegment();               // 开新段（新 muxer）
            segStartUs_ = lastPtsUs_;    // 新段时间起点 = 当前 IDR 帧
        }

        current_->write(data, info);     // 帧写入当前段
    }

    /**
     * 停机收口（录像停止时调用）：
     * - SegmentMuxer::stop() 内部调 AMediaMuxer_stop → MP4 moov 索引
     *   落盘 → 文件变完整可播放；★ 必须先 stop 再 rename/上报。
     * - 无效段（时长/字节太小，如刚开就停）直接删除不留垃圾。
     * - 收口后做一次环形覆盖清理（enforceWatermark）。
     */
    void release() {
        pendingRotate_ = false;          // 清残留标志（锁档标志也一并视为作废）
        if (!current_) return;

        const QString f = current_->filePath();
        // 时长兜底：lastPts 不可用时给 0（按无效处理）
        const qint64 durUs = (segStartUs_ >= 0 && lastPtsUs_ > segStartUs_)
                             ? (lastPtsUs_ - segStartUs_) : 0;
        const qint64 bytes = current_->stop();   // ★ moov 在这里写入
        current_.reset();

        if (bytes > 0 && durUs > 0) {
            cb_(f, durUs, bytes);                        // 正常上报
            storage_.enforceWatermark(Config::KEEP_FREE_MB);
        } else {
            QFile::remove(f);   // 无效半截文件，直接删
        }
        segStartUs_ = -1;       // 复位计时，供下次录像复用
        lastPtsUs_  = -1;
    }

private:
    /**
     * 开新段：
     * 1) 新建 SegmentMuxer，路径按普通段生成（normal/rec_*.mp4）；
     *    锁定段的 event 路径不在这里定，而是在 finishCurrent 改名时生成
     *    （因为是否锁档要到封口那一刻才知道）；
     * 2) csd（编码参数集 SPS/PPS）从编码器 getOutputFormat 取——
     *    每个 muxer start 都必须喂 csd，否则新段 mp4 无法解码。
     * 任一步失败：current_ 保持空，write() 会把帧丢弃（宁丢帧不崩）。
     */
    void openSegment() {
        auto m = std::make_unique<SegmentMuxer>();
        if (!m->open(storage_.newSegmentPath(false))) return;   // 打开失败

        // ★ csd 的正确来源：编码器的输出 format（自带 csd-0/csd-1）
        AMediaFormat* fmt = AMediaCodec_getOutputFormat(codec_);
        const bool ok = m->start(fmt);   // muxer 初始化（写 ftyp 等）
        AMediaFormat_delete(fmt);
        if (!ok) return;

        current_ = std::move(m);         // 成功才切换活跃段
    }

    /**
     * 封旧段（编码输出线程）：
     * 顺序铁律：先 stop（写 moov，文件完整）→ 再 rename（锁档移动）。
     * 若反过来 rename 后 moov 会写到旧路径，产生残缺文件。
     * 锁档：rename 到 event/ 前缀路径；失败则降级留在 normal/
     * （数据不丢，只是不锁定）——任何分支都会走回调 + 水位清理。
     */
    void finishCurrent(qint64 durUs) {
        const QString f = current_->filePath();
        const qint64 bytes = current_->stop();    // ★ 先封口，moov 落盘

        if (pendingLock_.exchange(false)) {       // 一次性消费锁档标志
            // 锁档：移入 event/；失败则降级为普通段（数据不丢）
            const QString ev = storage_.newSegmentPath(true);   // event/event_*.mp4
            if (QFile::rename(f, ev)) {
                storage_.enforceWatermark(Config::KEEP_FREE_MB);
                cb_(ev, durUs, bytes);            // 上报 event 路径 → 列表带🔒
                return;
            }
            // rename 失败（跨设备/权限等）→ 走下面普通段分支
        }
        storage_.enforceWatermark(Config::KEEP_FREE_MB);
        cb_(f, durUs, bytes);                     // 普通段上报
    }

    StorageManager& storage_;                 // 存储管理（引用，外部持有）
    FinishedCb      cb_;                      // 段完成回调
    AMediaCodec*    codec_     = nullptr;     // 编码器（csd 提取用）
    std::unique_ptr<SegmentMuxer> current_;   // 当前活跃 muxer
    std::atomic<bool> pendingRotate_{false};  // 切段请求（rotate/lock 共用）
    std::atomic<bool> pendingLock_ {false};   // 锁档请求
    qint64 segStartUs_ = -1;                  // 当前段起始 PTS(us)
    qint64 lastPtsUs_  = -1;                  // 最近一帧 PTS(us)
};

#endif // SEGMENTMUXERMANAGER_H
