#include "playbacksession.h"

#include "audiooutputcontroller.h"
#include "packetqueue.h"
#include "playbackclock.h"
#include "playbackcontrol.h"

#include <QAudioFormat>
#include <QByteArray>
#include <QDebug>
#include <QFileInfo>
#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

QString ffmpegErrorToString(int errorCode)
{
    char errorBuffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_make_error_string(errorBuffer, sizeof(errorBuffer), errorCode);
    return QString::fromUtf8(errorBuffer);
}

QString formatPlaybackName(const QString &prefix, const QString &filePath)
{
    return QObject::tr("%1: %2").arg(prefix, QFileInfo(filePath).fileName());
}

QString formatPositionText(std::int64_t positionMs)
{
    const std::int64_t totalSeconds = std::max<std::int64_t>(0, positionMs) / 1000;
    const std::int64_t hours = totalSeconds / 3600;
    const std::int64_t minutes = (totalSeconds % 3600) / 60;
    const std::int64_t seconds = totalSeconds % 60;

    if (hours > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hours, 2, 10, QLatin1Char('0'))
            .arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(seconds, 2, 10, QLatin1Char('0'));
    }

    return QStringLiteral("%1:%2")
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(seconds, 2, 10, QLatin1Char('0'));
}

AVSampleFormat toAvSampleFormat(QAudioFormat::SampleFormat sampleFormat)
{
    switch (sampleFormat) {
    case QAudioFormat::UInt8:
        return AV_SAMPLE_FMT_U8;
    case QAudioFormat::Int16:
        return AV_SAMPLE_FMT_S16;
    case QAudioFormat::Int32:
        return AV_SAMPLE_FMT_S32;
    case QAudioFormat::Float:
        return AV_SAMPLE_FMT_FLT;
    case QAudioFormat::Unknown:
    case QAudioFormat::NSampleFormats:
        break;
    }
    return AV_SAMPLE_FMT_NONE;
}

std::int64_t streamTimestampToMs(const AVStream *stream, std::int64_t timestamp)
{
    if (stream == nullptr || timestamp == AV_NOPTS_VALUE) {
        return -1;
    }
    return av_rescale_q(timestamp, stream->time_base, AVRational {1, 1000});
}

template<typename Function>
void invokeAudio(AudioOutputController *audioOutput, Function &&function)
{
    if (QThread::currentThread() == audioOutput->thread()) {
        function();
        return;
    }
    QMetaObject::invokeMethod(audioOutput,
                              std::forward<Function>(function),
                              Qt::BlockingQueuedConnection);
}

} // namespace

class PlaybackSession::Impl
{
public:
    Impl(QString filePath,
         std::shared_ptr<PlaybackControl> control,
         AudioOutputController *audioOutput,
         Callbacks callbacks)
        : m_filePath(std::move(filePath))
        , m_control(std::move(control))
        , m_audioOutput(audioOutput)
        , m_callbacks(std::move(callbacks))
        , m_videoPackets(96, 16 * 1024 * 1024)
        , m_audioPackets(192, 4 * 1024 * 1024)
    {
    }

    ~Impl()
    {
        cleanup();
    }

    Result execute()
    {
        if (!openMedia()) {
            cleanup();
            return m_control->stopRequested.load() ? Result::Stopped : Result::Error;
        }

        m_wallClock.reset(0);
        if (m_control->pauseRequested.load()) {
            m_wallClock.pause();
            if (m_audioStreamIndex >= 0) {
                invokeAudio(m_audioOutput,
                            [this]() { m_audioOutput->suspendOutput(); });
            }
            notifyState(Player::State::Paused);
            notifyStatus(formatPlaybackName(QObject::tr("已暂停"), m_filePath));
        } else {
            notifyState(Player::State::Playing);
            notifyStatus(formatPlaybackName(QObject::tr("正在播放"), m_filePath));
        }

        m_videoThread = std::thread([this]() { videoDecodeLoop(); });
        if (m_audioStreamIndex >= 0) {
            m_audioThread = std::thread([this]() { audioDecodeLoop(); });
        }

        demuxLoop();

        m_videoPackets.wakeAll();
        m_audioPackets.wakeAll();
        m_control->condition.notify_all();
        if (m_videoThread.joinable()) {
            m_videoThread.join();
        }
        if (m_audioThread.joinable()) {
            m_audioThread.join();
        }

        stopAudioOutput();

        if (hasError()) {
            return Result::Error;
        }
        if (m_control->stopRequested.load()) {
            return Result::Stopped;
        }

        if (m_callbacks.positionChanged) {
            m_callbacks.positionChanged(m_durationMs);
        }
        return Result::Finished;
    }

    QString errorString() const
    {
        std::lock_guard<std::mutex> locker(m_errorMutex);
        return m_errorString;
    }

    std::int64_t durationMs() const
    {
        return m_durationMs;
    }

private:
    static int interruptCallback(void *opaque)
    {
        auto *self = static_cast<Impl *>(opaque);
        return self->shouldStop() ? 1 : 0;
    }

    bool openMedia()
    {
        m_formatContext = avformat_alloc_context();
        if (m_formatContext == nullptr) {
            fail(QObject::tr("创建媒体上下文失败"));
            return false;
        }
        m_formatContext->interrupt_callback.callback = &Impl::interruptCallback;
        m_formatContext->interrupt_callback.opaque = this;

        int result = avformat_open_input(&m_formatContext,
                                         m_filePath.toUtf8().constData(),
                                         nullptr,
                                         nullptr);
        if (result < 0) {
            fail(QObject::tr("打开文件失败: %1").arg(ffmpegErrorToString(result)));
            return false;
        }

        result = avformat_find_stream_info(m_formatContext, nullptr);
        if (result < 0) {
            fail(QObject::tr("读取流信息失败: %1").arg(ffmpegErrorToString(result)));
            return false;
        }

        m_durationMs = m_formatContext->duration > 0
                           ? m_formatContext->duration / (AV_TIME_BASE / 1000)
                           : 0;
        m_mediaStartUs = m_formatContext->start_time != AV_NOPTS_VALUE
                             ? m_formatContext->start_time
                             : 0;
        if (m_callbacks.durationChanged) {
            m_callbacks.durationChanged(m_durationMs);
        }
        if (m_callbacks.positionChanged) {
            std::int64_t initialPositionMs = 0;
            {
                std::lock_guard<std::mutex> locker(m_control->mutex);
                if (m_control->seekRequested.load()) {
                    initialPositionMs = std::clamp<std::int64_t>(
                        m_control->seekPositionMs,
                        0,
                        m_durationMs > 0 ? m_durationMs
                                         : m_control->seekPositionMs);
                }
            }
            m_callbacks.positionChanged(initialPositionMs);
        }

        if (!openVideoDecoder() || !openAudioDecoder()) {
            return false;
        }

        m_packet = av_packet_alloc();
        if (m_packet == nullptr) {
            fail(QObject::tr("分配媒体包失败"));
            return false;
        }

        qInfo() << "Playback session opened" << m_filePath
                << "duration(ms)" << m_durationMs
                << "video stream" << m_videoStreamIndex
                << "audio stream" << m_audioStreamIndex;
        return true;
    }

    bool openVideoDecoder()
    {
        const AVCodec *codec = nullptr;
        const int streamIndex = av_find_best_stream(m_formatContext,
                                                    AVMEDIA_TYPE_VIDEO,
                                                    -1,
                                                    -1,
                                                    &codec,
                                                    0);
        if (streamIndex < 0) {
            fail(QObject::tr("没有找到可用的视频流: %1")
                     .arg(ffmpegErrorToString(streamIndex)));
            return false;
        }

        m_videoStreamIndex = streamIndex;
        m_videoStream = m_formatContext->streams[streamIndex];
        m_videoStreamStartMs = m_videoStream->start_time != AV_NOPTS_VALUE
                                   ? streamTimestampToMs(m_videoStream,
                                                         m_videoStream->start_time)
                                   : 0;
        m_videoCodecContext = avcodec_alloc_context3(codec);
        if (m_videoCodecContext == nullptr) {
            fail(QObject::tr("创建视频解码器上下文失败"));
            return false;
        }

        int result = avcodec_parameters_to_context(m_videoCodecContext,
                                                   m_videoStream->codecpar);
        if (result >= 0) {
            result = avcodec_open2(m_videoCodecContext, codec, nullptr);
        }
        if (result < 0) {
            fail(QObject::tr("打开视频解码器失败: %1")
                     .arg(ffmpegErrorToString(result)));
            return false;
        }
        return true;
    }

    bool openAudioDecoder()
    {
        const AVCodec *codec = nullptr;
        const int streamIndex = av_find_best_stream(m_formatContext,
                                                    AVMEDIA_TYPE_AUDIO,
                                                    -1,
                                                    -1,
                                                    &codec,
                                                    0);
        if (streamIndex < 0) {
            return true;
        }

        m_audioStreamIndex = streamIndex;
        m_audioStream = m_formatContext->streams[streamIndex];
        m_audioStreamStartMs = m_audioStream->start_time != AV_NOPTS_VALUE
                                   ? streamTimestampToMs(m_audioStream,
                                                         m_audioStream->start_time)
                                   : 0;
        m_audioCodecContext = avcodec_alloc_context3(codec);
        if (m_audioCodecContext == nullptr) {
            fail(QObject::tr("创建音频解码器上下文失败"));
            return false;
        }

        int result = avcodec_parameters_to_context(m_audioCodecContext,
                                                   m_audioStream->codecpar);
        if (result >= 0) {
            result = avcodec_open2(m_audioCodecContext, codec, nullptr);
        }
        if (result < 0) {
            fail(QObject::tr("打开音频解码器失败: %1")
                     .arg(ffmpegErrorToString(result)));
            return false;
        }

        invokeAudio(m_audioOutput, [this]() {
            m_outputAudioFormat = m_audioOutput->defaultOutputFormat();
        });
        if (!m_outputAudioFormat.isValid()) {
            fail(QObject::tr("未找到可用的音频输出设备"));
            return false;
        }
        if (m_outputAudioFormat.sampleRate() <= 0) {
            m_outputAudioFormat.setSampleRate(std::max(1, m_audioCodecContext->sample_rate));
        }
        if (m_outputAudioFormat.channelCount() <= 0) {
            m_outputAudioFormat.setChannelCount(
                std::max(1, m_audioCodecContext->ch_layout.nb_channels));
        }
        if (m_outputAudioFormat.sampleFormat() == QAudioFormat::Unknown) {
            m_outputAudioFormat.setSampleFormat(QAudioFormat::Int16);
        }

        m_outputSampleFormat = toAvSampleFormat(m_outputAudioFormat.sampleFormat());
        if (m_outputSampleFormat == AV_SAMPLE_FMT_NONE) {
            fail(QObject::tr("当前音频设备的采样格式暂不支持"));
            return false;
        }

        av_channel_layout_default(&m_outputChannelLayout,
                                  m_outputAudioFormat.channelCount());
        m_outputChannelLayoutInitialized = true;
        if (!createResampler()) {
            return false;
        }

        QString startError;
        invokeAudio(m_audioOutput, [this, &startError]() {
            startError = m_audioOutput->startOutput(m_outputAudioFormat);
        });
        if (!startError.isEmpty()) {
            fail(startError);
            return false;
        }
        m_audioOutputStarted = true;
        m_audioBufferLimitBytes = m_outputAudioFormat.bytesForDuration(200000);
        if (m_audioBufferLimitBytes <= 0) {
            m_audioBufferLimitBytes = 32768;
        }
        return true;
    }

    bool createResampler()
    {
        if (m_swrContext != nullptr) {
            swr_free(&m_swrContext);
        }
        int result = swr_alloc_set_opts2(&m_swrContext,
                                         &m_outputChannelLayout,
                                         m_outputSampleFormat,
                                         m_outputAudioFormat.sampleRate(),
                                         &m_audioCodecContext->ch_layout,
                                         m_audioCodecContext->sample_fmt,
                                         m_audioCodecContext->sample_rate,
                                         0,
                                         nullptr);
        if (result >= 0 && m_swrContext != nullptr) {
            result = swr_init(m_swrContext);
        }
        if (result < 0 || m_swrContext == nullptr) {
            fail(QObject::tr("初始化音频重采样器失败: %1")
                     .arg(ffmpegErrorToString(result)));
            return false;
        }
        return true;
    }

    void demuxLoop()
    {
        bool reachedEndOfFile = false;
        while (!shouldStop()) {
            if (m_control->seekRequested.load()) {
                if (!performSeek()) {
                    break;
                }
                reachedEndOfFile = false;
                continue;
            }

            if (reachedEndOfFile) {
                if (decodersDrained()) {
                    m_abortRequested.store(true);
                    m_videoPackets.wakeAll();
                    m_audioPackets.wakeAll();
                    m_control->condition.notify_all();
                    break;
                }

                std::unique_lock<std::mutex> locker(m_control->mutex);
                m_control->condition.wait_for(
                    locker,
                    std::chrono::milliseconds(50),
                    [this]() {
                        return shouldStop()
                               || m_control->seekRequested.load()
                               || decodersDrained();
                    });
                continue;
            }

            if (!waitForPlaybackPermission(true)) {
                break;
            }
            if (m_control->seekRequested.load()) {
                continue;
            }

            const int result = av_read_frame(m_formatContext, m_packet);
            if (result == AVERROR_EOF) {
                const int serial = m_control->serial.load();
                const bool videoQueued = m_videoPackets.pushEndOfStream(
                    serial, [this]() { return shouldInterruptQueueWait(); });
                const bool audioQueued = m_audioStreamIndex < 0
                                         || m_audioPackets.pushEndOfStream(
                                             serial,
                                             [this]() {
                                                 return shouldInterruptQueueWait();
                                             });
                if (videoQueued && audioQueued) {
                    reachedEndOfFile = true;
                }
                continue;
            }
            if (result < 0) {
                if (!shouldStop()) {
                    fail(QObject::tr("读取媒体数据失败: %1")
                             .arg(ffmpegErrorToString(result)));
                }
                break;
            }

            const int serial = m_control->serial.load();
            bool queued = true;
            if (m_packet->stream_index == m_videoStreamIndex) {
                queued = m_videoPackets.pushPacket(
                    m_packet, serial, [this]() { return shouldInterruptQueueWait(); });
            } else if (m_packet->stream_index == m_audioStreamIndex) {
                queued = m_audioPackets.pushPacket(
                    m_packet, serial, [this]() { return shouldInterruptQueueWait(); });
            }
            av_packet_unref(m_packet);

            if (!queued && !shouldStop() && !m_control->seekRequested.load()
                && !(m_control->pauseRequested.load()
                     && !m_control->seekInProgress.load())) {
                fail(QObject::tr("复制媒体包失败"));
                break;
            }
        }
        if (!decodersDrained()) {
            m_abortRequested.store(true);
        }
    }

    bool decodersDrained() const
    {
        return m_videoDrained.load()
               && (m_audioStreamIndex < 0 || m_audioDrained.load());
    }

    bool performSeek()
    {
        std::int64_t targetMs = 0;
        {
            std::lock_guard<std::mutex> locker(m_control->mutex);
            if (!m_control->seekRequested.exchange(false)) {
                return true;
            }
            targetMs = std::clamp<std::int64_t>(m_control->seekPositionMs,
                                                0,
                                                m_durationMs > 0
                                                    ? m_durationMs
                                                    : m_control->seekPositionMs);
        }

        const bool seekToEnd = m_durationMs > 0 && targetMs >= m_durationMs;
        m_seekToEnd.store(seekToEnd);
        notifyState(Player::State::Seeking);
        const std::int64_t seekTimestampMs = seekToEnd
                                                 ? std::max<std::int64_t>(0, targetMs - 1)
                                                 : targetMs;
        const std::int64_t targetUs = m_mediaStartUs + seekTimestampMs * 1000;
        const int result = av_seek_frame(m_formatContext,
                                         -1,
                                         targetUs,
                                         AVSEEK_FLAG_BACKWARD);
        if (result < 0) {
            fail(QObject::tr("跳转播放位置失败: %1")
                     .arg(ffmpegErrorToString(result)));
            return false;
        }

        avformat_flush(m_formatContext);
        av_packet_unref(m_packet);
        const int serial = m_control->serial.fetch_add(1) + 1;
        m_seekTargetMs.store(targetMs);
        m_playbackBaseMs.store(targetMs);
        m_videoDrained.store(false);
        m_audioDrained.store(m_audioStreamIndex < 0);
        m_control->seekInProgress.store(true);
        m_wallClock.reset(targetMs);
        if (m_control->pauseRequested.load()) {
            m_wallClock.pause();
        }
        m_videoPackets.clearAndPushFlush(serial);
        if (m_audioStreamIndex >= 0) {
            m_audioPackets.clearAndPushFlush(serial);
        }
        m_control->condition.notify_all();

        if (m_callbacks.positionChanged) {
            m_callbacks.positionChanged(targetMs);
        }
        notifyStatus(QObject::tr("正在跳转到 %1: %2")
                         .arg(formatPositionText(targetMs),
                              QFileInfo(m_filePath).fileName()));
        return true;
    }

    void videoDecodeLoop()
    {
        AVFrame *frame = av_frame_alloc();
        AVFrame *lastEndSeekFrame = av_frame_alloc();
        if (frame == nullptr || lastEndSeekFrame == nullptr) {
            fail(QObject::tr("分配视频帧失败"));
            av_frame_free(&frame);
            av_frame_free(&lastEndSeekFrame);
            return;
        }

        int decoderSerial = m_control->serial.load();
        bool hasLastEndSeekFrame = false;
        while (!shouldStop()) {
            PacketQueue::Item item;
            if (!m_videoPackets.pop(item, [this]() { return shouldStop(); })) {
                break;
            }

            if (item.type == PacketQueue::ItemType::Flush) {
                avcodec_flush_buffers(m_videoCodecContext);
                av_frame_unref(frame);
                av_frame_unref(lastEndSeekFrame);
                hasLastEndSeekFrame = false;
                decoderSerial = item.serial;
                m_videoDrained.store(false);
                continue;
            }
            if (item.serial != m_control->serial.load()) {
                continue;
            }

            const AVPacket *packet = item.type == PacketQueue::ItemType::EndOfStream
                                         ? nullptr
                                         : item.packet;
            int result = avcodec_send_packet(m_videoCodecContext, packet);
            if (result < 0 && result != AVERROR_EOF && result != AVERROR(EAGAIN)) {
                fail(QObject::tr("发送视频包到解码器失败: %1")
                         .arg(ffmpegErrorToString(result)));
                break;
            }

            while (!shouldStop()) {
                result = avcodec_receive_frame(m_videoCodecContext, frame);
                if (result == AVERROR(EAGAIN)) {
                    break;
                }
                if (result == AVERROR_EOF) {
                    if (hasLastEndSeekFrame
                        && m_seekToEnd.load()
                        && m_control->seekInProgress.load()
                        && decoderSerial == m_control->serial.load()) {
                        presentVideoFrame(lastEndSeekFrame, decoderSerial, true);
                        av_frame_unref(lastEndSeekFrame);
                        hasLastEndSeekFrame = false;
                    }
                    break;
                }
                if (result < 0) {
                    fail(QObject::tr("读取视频帧失败: %1")
                             .arg(ffmpegErrorToString(result)));
                    break;
                }
                if (m_seekToEnd.load()
                    && m_control->seekInProgress.load()
                    && decoderSerial == m_control->serial.load()) {
                    av_frame_unref(lastEndSeekFrame);
                    const int referenceResult = av_frame_ref(lastEndSeekFrame,
                                                             frame);
                    if (referenceResult < 0) {
                        fail(QObject::tr("保存视频末帧失败: %1")
                                 .arg(ffmpegErrorToString(referenceResult)));
                        break;
                    }
                    hasLastEndSeekFrame = true;
                } else if (!presentVideoFrame(frame, decoderSerial)) {
                    break;
                }
                av_frame_unref(frame);
            }

            if (item.type == PacketQueue::ItemType::EndOfStream) {
                m_videoDrained.store(true);
                m_control->condition.notify_all();
            }
        }

        av_frame_free(&frame);
        av_frame_free(&lastEndSeekFrame);
    }

    bool presentVideoFrame(AVFrame *frame, int decoderSerial, bool forcePresentation = false)
    {
        if (decoderSerial != m_control->serial.load()) {
            return true;
        }
        if (!waitForPlaybackPermission(true)) {
            return false;
        }

        const std::int64_t rawPtsMs = streamTimestampToMs(
            m_videoStream, frame->best_effort_timestamp);
        const std::int64_t framePositionMs = rawPtsMs >= 0
                                                 ? std::max<std::int64_t>(
                                                       0, rawPtsMs - m_videoStreamStartMs)
                                                 : -1;
        if (!forcePresentation
            && m_control->seekInProgress.load() && framePositionMs >= 0
            && framePositionMs < m_seekTargetMs.load()) {
            return true;
        }

        if (!forcePresentation && !synchronizeVideo(framePositionMs, decoderSerial)) {
            return !shouldStop();
        }
        if (decoderSerial != m_control->serial.load()) {
            return true;
        }

        if (frame->width <= 0 || frame->height <= 0
            || frame->format == AV_PIX_FMT_NONE) {
            fail(QObject::tr("视频帧信息无效"));
            return false;
        }

        m_swsContext = sws_getCachedContext(
            m_swsContext,
            frame->width,
            frame->height,
            static_cast<AVPixelFormat>(frame->format),
            frame->width,
            frame->height,
            AV_PIX_FMT_RGB24,
            SWS_BILINEAR,
            nullptr,
            nullptr,
            nullptr);
        if (m_swsContext == nullptr) {
            fail(QObject::tr("创建像素格式转换器失败"));
            return false;
        }

        QImage image(frame->width, frame->height, QImage::Format_RGB888);
        if (image.isNull()) {
            fail(QObject::tr("分配视频图像失败"));
            return false;
        }
        uint8_t *destinationData[4] = {image.bits(), nullptr, nullptr, nullptr};
        int destinationLinesize[4] = {
            static_cast<int>(image.bytesPerLine()), 0, 0, 0
        };
        sws_scale(m_swsContext,
                  frame->data,
                  frame->linesize,
                  0,
                  frame->height,
                  destinationData,
                  destinationLinesize);

        if (decoderSerial != m_control->serial.load()) {
            return true;
        }

        if (m_callbacks.frameReady) {
            m_callbacks.frameReady(image);
        }
        if (framePositionMs >= 0 && m_callbacks.positionChanged) {
            m_callbacks.positionChanged(framePositionMs);
        }

        if (m_control->seekInProgress.exchange(false)) {
            if (!forcePresentation) {
                const bool paused = m_control->pauseRequested.load();
                notifyState(paused ? Player::State::Paused : Player::State::Playing);
                notifyStatus(QObject::tr("已跳转到 %1（%2）: %3")
                                 .arg(formatPositionText(framePositionMs),
                                      paused ? QObject::tr("已暂停")
                                             : QObject::tr("正在播放"),
                                      QFileInfo(m_filePath).fileName()));
            }
            m_control->condition.notify_all();
        }

        publishStatistics(framePositionMs);
        return true;
    }

    bool synchronizeVideo(std::int64_t framePositionMs, int decoderSerial)
    {
        if (framePositionMs < 0 || m_control->seekInProgress.load()) {
            return true;
        }

        while (!shouldStop() && decoderSerial == m_control->serial.load()) {
            if (!waitForPlaybackPermission(true)) {
                return false;
            }
            const std::int64_t masterPositionMs = masterClockMs();
            const std::int64_t differenceMs = framePositionMs - masterPositionMs;
            m_lastAvDifferenceMs.store(differenceMs);
            if (differenceMs < -120) {
                m_droppedVideoFrames.fetch_add(1);
                return false;
            }
            if (differenceMs <= 2) {
                return true;
            }

            const int sleepMs = static_cast<int>(std::min<std::int64_t>(differenceMs, 20));
            std::unique_lock<std::mutex> locker(m_control->mutex);
            m_control->condition.wait_for(locker,
                                          std::chrono::milliseconds(sleepMs),
                                          [this, decoderSerial]() {
                                              return shouldStop()
                                                     || m_control->seekRequested.load()
                                                     || decoderSerial
                                                            != m_control->serial.load()
                                                     || m_control->pauseRequested.load();
                                          });
        }
        return false;
    }

    void audioDecodeLoop()
    {
        AVFrame *frame = av_frame_alloc();
        if (frame == nullptr) {
            fail(QObject::tr("分配音频帧失败"));
            return;
        }

        int decoderSerial = m_control->serial.load();
        while (!shouldStop()) {
            PacketQueue::Item item;
            if (!m_audioPackets.pop(item, [this]() { return shouldStop(); })) {
                break;
            }

            if (item.type == PacketQueue::ItemType::Flush) {
                avcodec_flush_buffers(m_audioCodecContext);
                av_frame_unref(frame);
                decoderSerial = item.serial;
                m_audioDrained.store(false);
                if (!restartAudioAfterSeek()) {
                    break;
                }
                continue;
            }
            if (item.serial != m_control->serial.load()) {
                continue;
            }

            const AVPacket *packet = item.type == PacketQueue::ItemType::EndOfStream
                                         ? nullptr
                                         : item.packet;
            int result = avcodec_send_packet(m_audioCodecContext, packet);
            if (result < 0 && result != AVERROR_EOF && result != AVERROR(EAGAIN)) {
                fail(QObject::tr("发送音频包到解码器失败: %1")
                         .arg(ffmpegErrorToString(result)));
                break;
            }

            while (!shouldStop()) {
                result = avcodec_receive_frame(m_audioCodecContext, frame);
                if (result == AVERROR(EAGAIN)) {
                    break;
                }
                if (result == AVERROR_EOF) {
                    break;
                }
                if (result < 0) {
                    fail(QObject::tr("读取音频帧失败: %1")
                             .arg(ffmpegErrorToString(result)));
                    break;
                }
                if (!processAudioFrame(frame, decoderSerial)) {
                    break;
                }
                av_frame_unref(frame);
            }

            if (item.type == PacketQueue::ItemType::EndOfStream) {
                drainResampler(decoderSerial);
                if (!shouldStop()) {
                    waitForAudioDrain();
                }
                m_audioDrained.store(true);
                m_control->condition.notify_all();
            }
        }
        av_frame_free(&frame);
    }

    bool processAudioFrame(AVFrame *frame, int decoderSerial)
    {
        if (decoderSerial != m_control->serial.load()) {
            return true;
        }
        if (m_seekToEnd.load()) {
            return true;
        }
        if (!waitForPlaybackPermission(true)) {
            return false;
        }

        const std::int64_t outputSamples64 = av_rescale_rnd(
            swr_get_delay(m_swrContext, m_audioCodecContext->sample_rate)
                + frame->nb_samples,
            m_outputAudioFormat.sampleRate(),
            m_audioCodecContext->sample_rate,
            AV_ROUND_UP);
        if (outputSamples64 <= 0) {
            return true;
        }
        if (outputSamples64 > std::numeric_limits<int>::max()) {
            fail(QObject::tr("音频输出采样数过大"));
            return false;
        }
        const int outputSamples = static_cast<int>(outputSamples64);

        QByteArray audioData;
        int convertedSamples = 0;
        if (!convertAudio(frame->extended_data,
                          frame->nb_samples,
                          outputSamples,
                          audioData,
                          convertedSamples)) {
            return false;
        }

        const std::int64_t rawPtsMs = streamTimestampToMs(
            m_audioStream, frame->best_effort_timestamp);
        const std::int64_t frameStartMs = rawPtsMs >= 0
                                              ? std::max<std::int64_t>(
                                                    0, rawPtsMs - m_audioStreamStartMs)
                                              : -1;
        const std::int64_t frameDurationMs = convertedSamples > 0
                                                 ? av_rescale(convertedSamples,
                                                              1000,
                                                              m_outputAudioFormat.sampleRate())
                                                 : 0;
        const std::int64_t frameEndMs = frameStartMs >= 0
                                            ? frameStartMs + frameDurationMs
                                            : -1;

        int writeOffsetBytes = 0;
        if (m_control->seekInProgress.load() && frameStartMs >= 0 && frameEndMs >= 0) {
            const std::int64_t targetMs = m_seekTargetMs.load();
            if (frameEndMs <= targetMs) {
                return true;
            }
            if (frameStartMs < targetMs) {
                const int trimSamples = static_cast<int>(std::min<std::int64_t>(
                    convertedSamples,
                    av_rescale(targetMs - frameStartMs,
                               m_outputAudioFormat.sampleRate(),
                               1000)));
                writeOffsetBytes = trimSamples * m_outputAudioFormat.bytesPerFrame();
            }
        }

        return writeAudio(audioData.constData() + writeOffsetBytes,
                          static_cast<int>(audioData.size()) - writeOffsetBytes,
                          decoderSerial);
    }

    bool convertAudio(uint8_t *const *inputData,
                      int inputSamples,
                      int outputCapacity,
                      QByteArray &audioData,
                      int &convertedSamples)
    {
        const int capacityBytes = av_samples_get_buffer_size(
            nullptr,
            m_outputAudioFormat.channelCount(),
            outputCapacity,
            m_outputSampleFormat,
            1);
        if (capacityBytes < 0) {
            fail(QObject::tr("计算音频缓冲区大小失败: %1")
                     .arg(ffmpegErrorToString(capacityBytes)));
            return false;
        }

        audioData.resize(capacityBytes);
        uint8_t *outputData[1] = {
            reinterpret_cast<uint8_t *>(audioData.data())
        };
        convertedSamples = swr_convert(
            m_swrContext,
            outputData,
            outputCapacity,
            const_cast<const uint8_t **>(inputData),
            inputSamples);
        if (convertedSamples < 0) {
            fail(QObject::tr("音频重采样失败: %1")
                     .arg(ffmpegErrorToString(convertedSamples)));
            return false;
        }

        const int convertedBytes = av_samples_get_buffer_size(
            nullptr,
            m_outputAudioFormat.channelCount(),
            convertedSamples,
            m_outputSampleFormat,
            1);
        if (convertedBytes < 0) {
            fail(QObject::tr("计算音频输出大小失败: %1")
                     .arg(ffmpegErrorToString(convertedBytes)));
            return false;
        }
        audioData.resize(convertedBytes);
        return true;
    }

    bool writeAudio(const char *data, int size, int decoderSerial)
    {
        if (data == nullptr || size <= 0) {
            return true;
        }

        while (!shouldStop() && decoderSerial == m_control->serial.load()) {
            std::int64_t bufferedBytes = 0;
            invokeAudio(m_audioOutput, [this, &bufferedBytes]() {
                bufferedBytes = m_audioOutput->bufferedBytes();
            });
            if (bufferedBytes <= m_audioBufferLimitBytes) {
                break;
            }
            if (!waitForPlaybackPermission(true)) {
                return false;
            }
            std::unique_lock<std::mutex> locker(m_control->mutex);
            m_control->condition.wait_for(locker, std::chrono::milliseconds(5));
        }

        if (shouldStop() || decoderSerial != m_control->serial.load()) {
            return false;
        }
        const QByteArray bytes(data, size);
        invokeAudio(m_audioOutput, [this, &bytes]() {
            m_audioOutput->appendAudioData(bytes);
        });
        return true;
    }

    bool restartAudioAfterSeek()
    {
        if (!createResampler()) {
            return false;
        }
        QString startError;
        invokeAudio(m_audioOutput, [this, &startError]() {
            m_audioOutput->stopOutput();
            startError = m_audioOutput->startOutput(m_outputAudioFormat);
            if (startError.isEmpty() && m_control->pauseRequested.load()) {
                m_audioOutput->suspendOutput();
            }
        });
        if (!startError.isEmpty()) {
            fail(startError);
            return false;
        }
        return true;
    }

    void drainResampler(int decoderSerial)
    {
        while (!shouldStop() && decoderSerial == m_control->serial.load()) {
            const int delayedSamples = static_cast<int>(av_rescale_rnd(
                swr_get_delay(m_swrContext, m_audioCodecContext->sample_rate),
                m_outputAudioFormat.sampleRate(),
                m_audioCodecContext->sample_rate,
                AV_ROUND_UP));
            if (delayedSamples <= 0) {
                break;
            }
            QByteArray audioData;
            int convertedSamples = 0;
            if (!convertAudio(nullptr,
                              0,
                              delayedSamples,
                              audioData,
                              convertedSamples)
                || convertedSamples <= 0
                || !writeAudio(audioData.constData(),
                               static_cast<int>(audioData.size()),
                               decoderSerial)) {
                break;
            }
        }
    }

    void waitForAudioDrain()
    {
        const auto deadline = std::chrono::steady_clock::now()
                              + std::chrono::seconds(3);
        while (!shouldStop()
               && !m_control->seekRequested.load()
               && std::chrono::steady_clock::now() < deadline) {
            std::int64_t bufferedBytes = 0;
            invokeAudio(m_audioOutput, [this, &bufferedBytes]() {
                bufferedBytes = m_audioOutput->bufferedBytes();
            });
            if (bufferedBytes <= 0) {
                break;
            }
            std::unique_lock<std::mutex> locker(m_control->mutex);
            m_control->condition.wait_for(locker, std::chrono::milliseconds(10));
        }
    }

    bool waitForPlaybackPermission(bool allowSeekWork)
    {
        while (!shouldStop() && m_control->pauseRequested.load()
               && !m_control->seekRequested.load()
               && !(allowSeekWork && m_control->seekInProgress.load())) {
            m_wallClock.pause();
            std::unique_lock<std::mutex> locker(m_control->mutex);
            m_control->condition.wait_for(locker,
                                          std::chrono::milliseconds(50),
                                          [this, allowSeekWork]() {
                                              return shouldStop()
                                                     || !m_control->pauseRequested.load()
                                                     || m_control->seekRequested.load()
                                                     || (allowSeekWork
                                                         && m_control->seekInProgress.load());
                                          });
        }
        if (!m_control->pauseRequested.load()) {
            m_wallClock.resume();
        }
        return !shouldStop();
    }

    std::int64_t masterClockMs()
    {
        if (m_audioStreamIndex < 0 || !m_audioOutputStarted) {
            return m_wallClock.positionMs();
        }

        std::int64_t processedUsecs = 0;
        invokeAudio(m_audioOutput, [this, &processedUsecs]() {
            processedUsecs = m_audioOutput->processedUSecs();
        });
        return m_playbackBaseMs.load() + processedUsecs / 1000;
    }

    void publishStatistics(std::int64_t videoPositionMs)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastStatisticsAt < std::chrono::seconds(1)) {
            return;
        }
        m_lastStatisticsAt = now;

        const QString statistics = QObject::tr(
            "位置 %1 ms，A/V 差 %2 ms，视频队列 %3，音频队列 %4，丢帧 %5")
                                       .arg(videoPositionMs)
                                       .arg(m_lastAvDifferenceMs.load())
                                       .arg(m_videoPackets.packetCount())
                                       .arg(m_audioPackets.packetCount())
                                       .arg(m_droppedVideoFrames.load());
        qDebug().noquote() << statistics;
        if (m_callbacks.statisticsChanged) {
            m_callbacks.statisticsChanged(statistics);
        }
    }

    void notifyState(Player::State state)
    {
        if (m_callbacks.stateChanged) {
            m_callbacks.stateChanged(state);
        }
    }

    void notifyStatus(const QString &status)
    {
        if (m_callbacks.statusChanged) {
            m_callbacks.statusChanged(status);
        }
    }

    void fail(const QString &message)
    {
        {
            std::lock_guard<std::mutex> locker(m_errorMutex);
            if (m_errorString.isEmpty()) {
                m_errorString = message;
            }
        }
        m_abortRequested.store(true);
        m_videoPackets.wakeAll();
        m_audioPackets.wakeAll();
        m_control->condition.notify_all();
    }

    bool hasError() const
    {
        std::lock_guard<std::mutex> locker(m_errorMutex);
        return !m_errorString.isEmpty();
    }

    bool shouldStop() const
    {
        return m_control->stopRequested.load() || m_abortRequested.load();
    }

    bool shouldInterruptQueueWait() const
    {
        return shouldStop() || m_control->seekRequested.load()
               || (m_control->pauseRequested.load()
                   && !m_control->seekInProgress.load());
    }

    void stopAudioOutput()
    {
        if (!m_audioOutputStarted) {
            return;
        }
        invokeAudio(m_audioOutput, [this]() { m_audioOutput->stopOutput(); });
        m_audioOutputStarted = false;
    }

    void cleanup()
    {
        stopAudioOutput();
        if (m_packet != nullptr) {
            av_packet_free(&m_packet);
        }
        if (m_swrContext != nullptr) {
            swr_free(&m_swrContext);
        }
        if (m_swsContext != nullptr) {
            sws_freeContext(m_swsContext);
            m_swsContext = nullptr;
        }
        if (m_outputChannelLayoutInitialized) {
            av_channel_layout_uninit(&m_outputChannelLayout);
            m_outputChannelLayoutInitialized = false;
        }
        if (m_audioCodecContext != nullptr) {
            avcodec_free_context(&m_audioCodecContext);
        }
        if (m_videoCodecContext != nullptr) {
            avcodec_free_context(&m_videoCodecContext);
        }
        if (m_formatContext != nullptr) {
            avformat_close_input(&m_formatContext);
        }
    }

    QString m_filePath;
    std::shared_ptr<PlaybackControl> m_control;
    AudioOutputController *m_audioOutput = nullptr;
    Callbacks m_callbacks;

    AVFormatContext *m_formatContext = nullptr;
    AVCodecContext *m_videoCodecContext = nullptr;
    AVCodecContext *m_audioCodecContext = nullptr;
    AVStream *m_videoStream = nullptr;
    AVStream *m_audioStream = nullptr;
    AVPacket *m_packet = nullptr;
    SwsContext *m_swsContext = nullptr;
    SwrContext *m_swrContext = nullptr;
    AVChannelLayout m_outputChannelLayout = {};
    bool m_outputChannelLayoutInitialized = false;

    int m_videoStreamIndex = -1;
    int m_audioStreamIndex = -1;
    std::int64_t m_videoStreamStartMs = 0;
    std::int64_t m_audioStreamStartMs = 0;
    std::int64_t m_mediaStartUs = 0;
    std::int64_t m_durationMs = 0;

    QAudioFormat m_outputAudioFormat;
    AVSampleFormat m_outputSampleFormat = AV_SAMPLE_FMT_NONE;
    std::int64_t m_audioBufferLimitBytes = 0;
    bool m_audioOutputStarted = false;

    PacketQueue m_videoPackets;
    PacketQueue m_audioPackets;
    PlaybackClock m_wallClock;
    std::thread m_videoThread;
    std::thread m_audioThread;

    std::atomic_bool m_abortRequested {false};
    std::atomic_bool m_seekToEnd {false};
    std::atomic_bool m_videoDrained {false};
    std::atomic_bool m_audioDrained {true};
    std::atomic<std::int64_t> m_seekTargetMs {0};
    std::atomic<std::int64_t> m_playbackBaseMs {0};
    std::atomic<std::int64_t> m_lastAvDifferenceMs {0};
    std::atomic<std::int64_t> m_droppedVideoFrames {0};
    std::chrono::steady_clock::time_point m_lastStatisticsAt =
        std::chrono::steady_clock::now();
    mutable std::mutex m_errorMutex;
    QString m_errorString;
};

PlaybackSession::PlaybackSession(QString filePath,
                                 std::shared_ptr<PlaybackControl> control,
                                 AudioOutputController *audioOutput,
                                 Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(std::move(filePath),
                                    std::move(control),
                                    audioOutput,
                                    std::move(callbacks)))
{
}

PlaybackSession::~PlaybackSession() = default;

PlaybackSession::Result PlaybackSession::execute()
{
    return m_impl->execute();
}

QString PlaybackSession::errorString() const
{
    return m_impl->errorString();
}

std::int64_t PlaybackSession::durationMs() const
{
    return m_impl->durationMs();
}
