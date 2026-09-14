#include "playbackclock.h"

void PlaybackClock::reset(std::int64_t positionMs)
{
    std::lock_guard<std::mutex> locker(m_mutex);
    m_basePositionMs = positionMs;
    m_startedAt = SteadyClock::now();
}

void PlaybackClock::pause()
{
    std::lock_guard<std::mutex> locker(m_mutex);
    if (m_paused) {
        return;
    }

    m_basePositionMs += std::chrono::duration_cast<std::chrono::milliseconds>(
                            SteadyClock::now() - m_startedAt)
                            .count();
    m_paused = true;
}

void PlaybackClock::resume()
{
    std::lock_guard<std::mutex> locker(m_mutex);
    if (!m_paused) {
        return;
    }

    m_startedAt = SteadyClock::now();
    m_paused = false;
}

std::int64_t PlaybackClock::positionMs() const
{
    std::lock_guard<std::mutex> locker(m_mutex);
    if (m_paused) {
        return m_basePositionMs;
    }

    return m_basePositionMs
           + std::chrono::duration_cast<std::chrono::milliseconds>(
                 SteadyClock::now() - m_startedAt)
                 .count();
}
