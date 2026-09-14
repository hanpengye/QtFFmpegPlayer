#ifndef PLAYBACKCLOCK_H
#define PLAYBACKCLOCK_H

#include <chrono>
#include <cstdint>
#include <mutex>

class PlaybackClock
{
public:
    void reset(std::int64_t positionMs = 0);
    void pause();
    void resume();
    std::int64_t positionMs() const;

private:
    using SteadyClock = std::chrono::steady_clock;

    mutable std::mutex m_mutex;
    SteadyClock::time_point m_startedAt = SteadyClock::now();
    std::int64_t m_basePositionMs = 0;
    bool m_paused = false;
};

#endif // PLAYBACKCLOCK_H
