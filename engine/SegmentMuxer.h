#ifndef SEGMENTMUXER_H
#define SEGMENTMUXER_H

#include <media/NdkMediaMuxer.h>
#include <media/NdkMediaCodec.h>   // AMediaCodecBufferInfo
#include <media/NdkMediaFormat.h>
#include <QString>
#include <cstdio>
#include <unistd.h>               // fileno

/**
 * SegmentMuxer —— 一个录像分段的 MP4 封装器。
 *
 * ⚠️ NDK 差异：AMediaMuxer 只接受 fd，不接受路径——
 *    所以先 fopen 拿 FILE*，再 fileno() 转 fd 传给 muxer。
 *
 * ⚠️ 释放顺序铁律：先 AMediaMuxer_delete，再 fclose。
 *    反过来会写坏文件：muxer_stop 时还要往 fd 写 moov（MP4 索引），
 *    fd 先被关掉 → moov 丢失 → 文件只有 mdat 没索引，播放器打不开
 *    （这正是历史上"保存的视频读不了"的一类根因）。
 *
 * 【PTS 处理】每段 PTS 从 0 重新起算（减去本段第一帧的 PTS）——
 *   MP4 每个文件时间线独立，播放器 seek/时长才正确。
 */
class SegmentMuxer {
public:
    /**
     * 创建文件 + muxer。
     * @return false = fopen 失败（磁盘满/权限）或 muxer 创建失败，
     *         调用方（SegmentMuxerManager）会放弃本段。
     */
    bool open(const QString& path) {
        path_ = path.toStdString();
        file_ = fopen(path_.c_str(), "wb");       // 截断式创建新段文件
        if (!file_) return false;
        // mpeg_4 格式 → .mp4；fd 由 fileno 从 FILE* 取
        muxer_ = AMediaMuxer_new(fileno(file_), AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        return muxer_ != nullptr;
    }

    /**
     * 注册轨道并启动 muxer。
     * fmt 必须含 csd-0/csd-1（SPS/PPS，来自 AMediaCodec_getOutputFormat）；
     * 每个新段的 muxer start 都要重新喂 csd，否则新 mp4 无法解码。
     */
    bool start(AMediaFormat* fmt) {
        if (!muxer_) return false;
        track_ = AMediaMuxer_addTrack(muxer_, fmt);     // 返回轨道号
        if (track_ < 0) return false;
        started_ = (AMediaMuxer_start(muxer_) == AMEDIA_OK);   // 写 ftyp 头
        return started_;
    }

    bool isStarted() const { return started_; }
    QString filePath() const { return QString::fromStdString(path_); }

    /**
     * 写一帧编码数据。
     * info.presentationTimeUs 是编码器全局时间戳，这里平移成
     * 段内相对时间（首帧=0）；data+offset 指向真实 payload。
     */
    void write(const uint8_t* data, const AMediaCodecBufferInfo& info) {
        if (!started_) return;
        if (startPtsUs_ < 0) startPtsUs_ = info.presentationTimeUs;  // 首帧基准
        AMediaCodecBufferInfo rel = info;
        rel.presentationTimeUs = info.presentationTimeUs - startPtsUs_; // 段内从 0 起
        AMediaMuxer_writeSampleData(muxer_, track_, data + info.offset, &rel);
    }

    /**
     * 封口。返回文件字节数（供回调显示/无效段判断）。
     * 顺序：① AMediaMuxer_stop → 写 moov（索引落盘，文件从此可播）
     *       ② AMediaMuxer_delete（释放 muxer，fd 仍有效）
     *       ③ fflush + ftell 取大小 + fclose（关文件）
     * 幂等：muxer_/file_ 置空后重复调用安全。
     */
    qint64 stop() {
        if (muxer_) {
            if (started_) AMediaMuxer_stop(muxer_);   // ★ moov 在这里写入
            AMediaMuxer_delete(muxer_);               // ① 先删 muxer
            muxer_   = nullptr;
            started_ = false;
        }
        qint64 size = 0;
        if (file_) {                                  // ② 再关文件
            fflush(file_);
            size = ftell(file_);                      // 当前写位置 ≈ 文件大小
            fclose(file_);
            file_ = nullptr;
        }
        return size;
    }

private:
    std::string path_;        // 段文件路径（回调上报用）
    FILE*       file_  = nullptr;   // 文件句柄（muxer 的 fd 来源）
    AMediaMuxer* muxer_ = nullptr;
    ssize_t     track_ = -1;        // 视频轨道号
    bool        started_ = false;
    int64_t     startPtsUs_ = -1;   // 本段首帧 PTS（时间平移基准）
};

#endif // SEGMENTMUXER_H
