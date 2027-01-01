#ifndef RTSPPUBLISHER_H
#define RTSPPUBLISHER_H

// =====================================================================
// RtspPublisher.h -- 推流：把编码器 H.264 NALU 推到 MediaMTX
// ★ 支持两种协议，按 URL 前缀自动选择：
//   rtsp:// → FFmpeg RTSP muxer（ANNOUNCE/RECORD 信令、SDP、interleaved TCP）
//   rtmp:// → FFmpeg FLV muxer + RTMP 协议（handshake/connect/publish 由
//             avio_open2 + avformat_write_header 内部完成，flv 打包）
// 共同点：
//   - extradata(SPS+PPS)：RTSP→SDP sprop；RTMP→AVC sequence header
//   - interrupt_callback + socket 超时：服务器没开/中途失联都能数秒内
//     返回错误，绝无无限阻塞
//   - feed() 非阻塞（队列上限 60，忙则丢帧），绝不拖垮录像线程
//   - stop() 有界（2 秒）：超时 detach 并返回 false，调用方据此泄漏
//     本对象；不用 QThread（跨线程 delete 会崩）
// =====================================================================

#include <QString>
#include <QMutex>
#include <QQueue>
#include <QAtomicInt>
#include <functional>
#include <atomic>
#include <thread>
#include <chrono>
#include <vector>
#include <cstring>

extern "C" {                     // FFmpeg 是 C 库，必须 extern "C" 包裹
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/time.h>
}

class RtspPublisher {
public:
    using LogFn = std::function<void(const QString&)>;
    void setLogger(LogFn fn) { log_ = std::move(fn); }

    /** 析构即停。正常路径才允许析构（stop 返回 false 时调用方必须泄漏本对象）。 */
    ~RtspPublisher() { stop(); }

    /**
     * 启动推流（非阻塞：真正连接在 worker 线程里做）。
     * csd 为编码器输出的 SPS+PPS（Annex-B，含 00 00 00 01 起始码）。
     * 总返回 true——连接成败通过日志/状态反映，调用方无需等结果。
     */
    bool start(const QString& url, int w, int h, const uint8_t* csd, size_t csdSize) {
        stop();                                    // 复用前先清旧会话
        url_ = url; width_ = w; height_ = h;
        csd_.assign(csd, csd + csdSize);
        abort_.store(false);
        done_.store(false);
        running_.storeRelease(1);
        worker_ = std::thread([this] { run(); });
        return true;
    }

    /**
     * 线程安全喂帧（drain 线程调用）。
     * nal 可为单个 NALU 或 Annex-B 流，内部统一规整为 4 字节起始码。
     * ★ 非阻塞契约：只入队（上限 60，忙则丢帧），永不等待网络——
     *   这保证推流故障不影响录像落盘。
     */
    void feed(const uint8_t* nal, size_t size, int64_t ptsUs) {
        if (!running_.loadAcquire()) return;
        std::vector<uint8_t> buf;
        buf.reserve(size + 4);
        if (size >= 4 && nal[0]==0 && nal[1]==0 && nal[2]==0 && nal[3]==1)
            buf.assign(nal, nal + size);           // 已是 4 字节起始码
        else if (size >= 3 && nal[0]==0 && nal[1]==0 && nal[2]==1) {
            buf.push_back(0);                       // 3 字节起始码 → 补齐 4 字节
            buf.insert(buf.end(), nal, nal + size);
        } else {
            buf.push_back(0);                       // 裸 NALU → 加起始码
            buf.push_back(0);
            buf.push_back(0);
            buf.push_back(1);
            buf.insert(buf.end(), nal, nal + size);
        }
        m_.lock();
        if (queue_.size() < 60)                     // 丢帧保护，绝不阻塞录像
            queue_.enqueue(Pkt{std::move(buf), ptsUs});
        m_.unlock();
    }

    /**
     * ★ 有界停止（最多 2 秒）。
     * 返回 true  = 工作线程已干净退出（调用方可 delete 本对象）；
     * 返回 false = 线程仍卡在网络 I/O（已 detach），调用方必须泄漏本对象。
     */
    bool stop() {
        abort_.store(true);            // ① 先打断一切阻塞中的 FFmpeg 调用
        running_.storeRelease(0);
        bool ok = true;
        if (worker_.joinable()) {
            for (int i = 0; i < 200 && !done_.load(); ++i)   // ② 最多等 2 秒
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (done_.load()) {
                worker_.join();        // 干净退出
            } else {
                worker_.detach();      // ③ 超时：分离
                ok = false;
            }
        }
        m_.lock();
        queue_.clear();
        m_.unlock();
        return ok;
    }

    bool running() const { return running_.loadAcquire() == 1; }

private:
    struct Pkt { std::vector<uint8_t> data; int64_t ptsUs; };

    void emitLog(const QString& s) { if (log_) log_(s); }

    // ★ interrupt_callback：FFmpeg 在每个可能阻塞的 I/O 点轮询它，
    // 返回 1 即中止当前操作（connect/header/frame/trailer 全覆盖）。
    // 对 RTSP（socket 层）和 RTMP（avio 层）同样生效。
    static int vpInterrupt(void* opaque) {
        auto* a = static_cast<std::atomic<bool>*>(opaque);
        return a->load() ? 1 : 0;
    }

    /** 工作线程主体：建上下文 → 连接 → 循环写帧 → 清理。 */
    void run() {
        avformat_network_init();
        AVFormatContext* fmt = nullptr;
        QByteArray urlBa = url_.toUtf8();

        // ★ 按协议选 muxer：rtsp:// → "rtsp"；rtmp:// → "flv"
        const bool isRtmp = url_.startsWith(QStringLiteral("rtmp://"), Qt::CaseInsensitive);
        const char* fmtName = isRtmp ? "flv" : "rtsp";

        if (avformat_alloc_output_context2(&fmt, nullptr, fmtName, urlBa.constData()) < 0 || !fmt) {
            emitLog("[push] FAIL: alloc rtsp context");
            finish(); return;
        }

        abort_.store(false);   // start 里的 stop() 可能置了 abort，这里复位
        fmt->interrupt_callback.callback = vpInterrupt;
        fmt->interrupt_callback.opaque   = &abort_;

        // ---- 视频轨道参数 ----
        AVStream* st = avformat_new_stream(fmt, nullptr);
        if (!st) { emitLog("[push] FAIL: new stream"); cleanup(fmt); finish(); return; }
        st->id = 0;
        st->time_base = AVRational{1, 90000};          // 90kHz，通用视频时间基
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id   = AV_CODEC_ID_H264;
        st->codecpar->codec_tag  = 0;
        st->codecpar->width      = width_;
        st->codecpar->height     = height_;
        // extradata(SPS+PPS)：RTSP→SDP sprop-parameter-sets；RTMP→AVC sequence header
        st->codecpar->extradata_size = (int)csd_.size();
        st->codecpar->extradata = (uint8_t*)av_mallocz(csd_.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(st->codecpar->extradata, csd_.data(), csd_.size());

        // ---- 协议相关选项 ----
        AVDictionary* opts = nullptr;
        if (isRtmp) {
            // ★ RTMP 需要显式 avio_open2（TCP 连接 + handshake 在这里完成），
            //   传入同一个 interrupt_callback 保证 stop() 可打断连接。
            AVIOInterruptCB icb{ vpInterrupt, &abort_ };
            if (avio_open2(&fmt->pb, urlBa.constData(), AVIO_FLAG_WRITE, &icb, &opts) < 0) {
                emitLog("[push] FAIL: rtmp connect " + url_);   // 服务器没开：数秒内到此
                av_dict_free(&opts);
                cleanup(fmt); finish(); return;
            }
            av_dict_set(&opts, "rtmp_buffer", "1000", 0);       // ms，低延迟
        } else {
            // RTSP：不要 avio_open2，连接+ANNOUNCE/RECORD 由 write_header 内部完成
            av_dict_set(&opts, "rtsp_transport", "tcp", 0);     // interleaved TCP，抗丢包
            av_dict_set(&opts, "stimeout", "3000000", 0);       // 3s socket I/O 超时（旧名）
            av_dict_set(&opts, "timeout",   "3000000", 0);      // 3s socket I/O 超时（新名）
        }

        int ret = avformat_write_header(fmt, &opts);   // RTMP 在这里发 connect/publish
        av_dict_free(&opts);
        if (ret < 0) {
            emitLog(QString("[push] FAIL: write_header/connect %1 (%2)").arg(url_).arg(ret));
            cleanup(fmt); finish(); return;
        }
        emitLog("[push] streaming -> " + url_);

        // ---- 写帧循环：2ms 轮询队列；连续 3 次写失败 = 服务器失联 ----
        int errStreak = 0;    // 连续失败计数（断流判定）
        while (running_.loadAcquire() && !abort_.load()) {
            Pkt p;
            m_.lock();
            if (!queue_.isEmpty()) p = queue_.dequeue();
            m_.unlock();
            if (p.data.empty()) { av_usleep(2000); continue; }  // 2ms 轮询，低延迟

            AVPacket* pkt = av_packet_alloc();
            if (av_new_packet(pkt, (int)p.data.size()) == 0) {
                memcpy(pkt->data, p.data.data(), p.data.size());
                // IDR(类型5) 标记关键帧，服务器依赖此做新观众秒开
                const uint8_t* q = p.data.data();
                if      (q[0]==0 && q[1]==0 && q[2]==1) q += 3;
                else if (q[0]==0 && q[1]==0 && q[2]==0 && q[3]==1) q += 4;
                uint8_t type = q[0] & 0x1F;                 // NALU 头低 5 位 = 类型
                pkt->flags = (type == 5) ? AV_PKT_FLAG_KEY : 0;
                pkt->pts = pkt->dts = p.ptsUs * 90;         // µs → 90kHz
                pkt->stream_index = 0;
                pkt->duration = 0;
                if (av_interleaved_write_frame(fmt, pkt) < 0) {
                    // 断流：socket 超时(3s)/abort 让这里尽快返回。
                    // 连续 3 次（约 9 秒）判定服务器失联，自停并上报。
                    if (++errStreak >= 3) {
                        emitLog("[push] write_frame error -> abort");
                        av_packet_free(&pkt);
                        break;
                    }
                } else {
                    errStreak = 0;                          // 成功即清零
                }
            }
            av_packet_free(&pkt);
        }

        emitLog("[push] stop streaming");
        cleanup(fmt);
        finish();   // ★ 最后一步：此后本线程不再读写成员，stop() 可安全 join
    }

    /** 清理：trailer（RTSP 发 TEARDOWN；RTMP 发 FCUnpublish）→ 关 avio → 释放上下文。 */
    void cleanup(AVFormatContext* fmt) {
        running_.storeRelease(0);
        if (fmt) {
            // trailer：RTSP 发 TEARDOWN；RTMP 发 FCUnpublish。
            // abort/stimeout 保证它不会无限阻塞。
            av_write_trailer(fmt);
            if (fmt->pb) avio_closep(&fmt->pb);   // RTSP 与 RTMP 都走这里
            avformat_free_context(fmt);
        }
        avformat_network_deinit();
    }

    /** 线程退出标记（stop() 看门狗依赖它判定能否 join）。 */
    void finish() {
        running_.storeRelease(0);
        done_.store(true);   // setjmp 点：此后本线程不再读写成员
    }

    QString url_;
    int width_ = 0, height_ = 0;
    std::vector<uint8_t> csd_;          // SPS+PPS（extradata 用）
    QAtomicInt running_{0};             // 喂帧开关（feed/running 读）
    std::atomic<bool> abort_{false};    // interrupt_callback 用
    std::atomic<bool> done_{false};     // 线程退出标记
    std::thread worker_;
    QMutex m_;
    QQueue<Pkt> queue_;                 // 待发队列（上限 60，忙则丢帧）
    LogFn log_;
};

#endif // RTSPPUBLISHER_H
