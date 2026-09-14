#ifndef FFMPEGPLAYER_H
#define FFMPEGPLAYER_H

#include "playerstate.h"

#include <QImage>
#include <QMutex>
#include <QThread>

#include <memory>

class AudioOutputController;
struct PlaybackControl;

class FfmpegPlayer : public QThread
{
    Q_OBJECT

public:
    explicit FfmpegPlayer(QObject *parent = nullptr);
    ~FfmpegPlayer() override;

    void loadFile(const QString &filePath, qint64 startPositionMs = 0);
    void pausePlayback();
    void resumePlayback();
    void stopPlayback();
    void seekTo(qint64 positionMs);

    bool isDecodingActive() const;
    Player::State state() const;

signals:
    void frameReady(const QImage &frame);
    void stateChanged(Player::State state);
    void playbackStateChanged(bool isPlaying);
    void statusChanged(const QString &message);
    void errorOccurred(const QString &message);
    void durationChanged(qint64 durationMs);
    void positionChanged(qint64 positionMs);
    void statisticsChanged(const QString &statistics);

protected:
    void run() override;

private:
    void setState(Player::State state);
    std::shared_ptr<PlaybackControl> playbackControl() const;

    mutable QMutex m_mutex;
    QString m_filePath;
    Player::State m_state = Player::State::Idle;
    std::shared_ptr<PlaybackControl> m_control;

    QThread m_audioThread;
    AudioOutputController *m_audioOutput = nullptr;
};

#endif // FFMPEGPLAYER_H
