#ifndef PLAYBACKCONTROL_H
#define PLAYBACKCONTROL_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

struct PlaybackControl
{
    std::atomic_bool stopRequested {false};
    std::atomic_bool pauseRequested {false};
    std::atomic_bool seekRequested {false};
    std::atomic_bool seekInProgress {false};
    std::atomic_int serial {0};

    mutable std::mutex mutex;
    std::condition_variable condition;
    std::int64_t seekPositionMs = 0;
};

#endif // PLAYBACKCONTROL_H
