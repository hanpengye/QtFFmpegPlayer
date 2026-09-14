#ifndef PLAYBACKSESSION_H
#define PLAYBACKSESSION_H

#include "playerstate.h"

#include <QImage>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>

class AudioOutputController;
struct PlaybackControl;

class PlaybackSession
{
public:
    enum class Result
    {
        Stopped,
        Finished,
        Error
    };

    struct Callbacks
    {
        std::function<void(Player::State)> stateChanged;
        std::function<void(const QImage &)> frameReady;
        std::function<void(const QString &)> statusChanged;
        std::function<void(std::int64_t)> durationChanged;
        std::function<void(std::int64_t)> positionChanged;
        std::function<void(const QString &)> statisticsChanged;
    };

    PlaybackSession(QString filePath,
                    std::shared_ptr<PlaybackControl> control,
                    AudioOutputController *audioOutput,
                    Callbacks callbacks);
    ~PlaybackSession();

    PlaybackSession(const PlaybackSession &) = delete;
    PlaybackSession &operator=(const PlaybackSession &) = delete;

    Result execute();
    QString errorString() const;
    std::int64_t durationMs() const;

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

#endif // PLAYBACKSESSION_H
