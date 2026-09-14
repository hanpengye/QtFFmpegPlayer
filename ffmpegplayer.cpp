#include "ffmpegplayer.h"

#include "audiooutputcontroller.h"
#include "playbackcontrol.h"
#include "playbacksession.h"

#include <QFileInfo>
#include <QMetaObject>
#include <QMutexLocker>

#include <utility>

namespace {

QString formatPlaybackName(const QString &prefix, const QString &filePath)
{
    return QObject::tr("%1: %2").arg(prefix, QFileInfo(filePath).fileName());
}

} // namespace

FfmpegPlayer::FfmpegPlayer(QObject *parent)
    : QThread(parent)
    , m_audioOutput(new AudioOutputController)
{
    qRegisterMetaType<Player::State>("Player::State");
    m_audioThread.setObjectName(QStringLiteral("AudioOutputThread"));
    m_audioOutput->moveToThread(&m_audioThread);
    m_audioThread.start();
}

FfmpegPlayer::~FfmpegPlayer()
{
    stopPlayback();

    AudioOutputController *audioOutput = m_audioOutput;
    m_audioOutput = nullptr;
    if (audioOutput != nullptr) {
        QMetaObject::invokeMethod(audioOutput,
                                  [audioOutput]() {
                                      audioOutput->stopOutput();
                                      delete audioOutput;
                                  },
                                  Qt::BlockingQueuedConnection);
    }
    m_audioThread.quit();
    m_audioThread.wait();
}

void FfmpegPlayer::loadFile(const QString &filePath, qint64 startPositionMs)
{
    if (filePath.isEmpty()) {
        return;
    }

    stopPlayback();
    const auto control = std::make_shared<PlaybackControl>();
    const qint64 safeStartPositionMs = qMax<qint64>(0, startPositionMs);
    if (safeStartPositionMs > 0) {
        control->seekPositionMs = safeStartPositionMs;
        control->seekRequested.store(true);
    }
    {
        QMutexLocker locker(&m_mutex);
        m_filePath = filePath;
        m_control = control;
    }
    setState(Player::State::Opening);
    emit statusChanged(formatPlaybackName(tr("正在打开"), filePath));
    start();
}

void FfmpegPlayer::pausePlayback()
{
    const auto control = playbackControl();
    if (!control || !isRunning()) {
        return;
    }

    control->pauseRequested.store(true);
    control->condition.notify_all();
    AudioOutputController *audioOutput = m_audioOutput;
    QMetaObject::invokeMethod(audioOutput,
                              [audioOutput]() { audioOutput->suspendOutput(); },
                              Qt::QueuedConnection);
    setState(Player::State::Paused);
    emit statusChanged(formatPlaybackName(tr("已暂停"), m_filePath));
}

void FfmpegPlayer::resumePlayback()
{
    const auto control = playbackControl();
    if (!control || !isRunning()) {
        return;
    }

    control->pauseRequested.store(false);
    control->condition.notify_all();
    AudioOutputController *audioOutput = m_audioOutput;
    QMetaObject::invokeMethod(audioOutput,
                              [audioOutput]() { audioOutput->resumeOutput(); },
                              Qt::QueuedConnection);
    setState(Player::State::Playing);
    emit statusChanged(formatPlaybackName(tr("正在播放"), m_filePath));
}

void FfmpegPlayer::stopPlayback()
{
    const auto control = playbackControl();
    if (control) {
        control->stopRequested.store(true);
        control->pauseRequested.store(false);
        control->condition.notify_all();
    }

    if (isRunning() && QThread::currentThread() != this) {
        wait();
    }
}

void FfmpegPlayer::seekTo(qint64 positionMs)
{
    const auto control = playbackControl();
    if (!control || !isRunning()) {
        return;
    }

    {
        std::lock_guard<std::mutex> locker(control->mutex);
        control->seekPositionMs = qMax<qint64>(0, positionMs);
        control->seekRequested.store(true);
    }
    control->condition.notify_all();
}

bool FfmpegPlayer::isDecodingActive() const
{
    return isRunning();
}

Player::State FfmpegPlayer::state() const
{
    QMutexLocker locker(&m_mutex);
    return m_state;
}

void FfmpegPlayer::run()
{
    QString filePath;
    std::shared_ptr<PlaybackControl> control;
    {
        QMutexLocker locker(&m_mutex);
        filePath = m_filePath;
        control = m_control;
    }
    if (filePath.isEmpty() || !control) {
        setState(Player::State::Idle);
        return;
    }

    PlaybackSession::Callbacks callbacks;
    callbacks.stateChanged = [this](Player::State state) { setState(state); };
    callbacks.frameReady = [this](const QImage &frame) { emit frameReady(frame); };
    callbacks.statusChanged = [this](const QString &message) {
        emit statusChanged(message);
    };
    callbacks.durationChanged = [this](std::int64_t durationMs) {
        emit durationChanged(durationMs);
    };
    callbacks.positionChanged = [this](std::int64_t positionMs) {
        emit positionChanged(positionMs);
    };
    callbacks.statisticsChanged = [this](const QString &statistics) {
        emit statisticsChanged(statistics);
    };

    PlaybackSession session(filePath,
                            control,
                            m_audioOutput,
                            std::move(callbacks));
    const PlaybackSession::Result result = session.execute();
    switch (result) {
    case PlaybackSession::Result::Finished:
        setState(Player::State::Finished);
        emit statusChanged(formatPlaybackName(tr("播放完成"), filePath));
        break;
    case PlaybackSession::Result::Stopped:
        setState(Player::State::Stopped);
        emit statusChanged(tr("已停止"));
        break;
    case PlaybackSession::Result::Error:
        setState(Player::State::Error);
        emit errorOccurred(session.errorString());
        break;
    }
}

void FfmpegPlayer::setState(Player::State state)
{
    bool changed = false;
    bool isPlaying = false;
    {
        QMutexLocker locker(&m_mutex);
        if (m_state != state) {
            m_state = state;
            changed = true;
        }
        const bool paused = m_control && m_control->pauseRequested.load();
        isPlaying = state == Player::State::Playing
                    || ((state == Player::State::Seeking
                         || state == Player::State::Buffering)
                        && !paused);
    }
    if (!changed) {
        return;
    }
    emit stateChanged(state);
    emit playbackStateChanged(isPlaying);
}

std::shared_ptr<PlaybackControl> FfmpegPlayer::playbackControl() const
{
    QMutexLocker locker(&m_mutex);
    return m_control;
}
