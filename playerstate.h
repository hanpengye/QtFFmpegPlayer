#ifndef PLAYERSTATE_H
#define PLAYERSTATE_H

#include <QObject>

namespace Player {
Q_NAMESPACE

enum class State
{
    Idle,
    Opening,
    Playing,
    Paused,
    Seeking,
    Buffering,
    Stopped,
    Finished,
    Error
};
Q_ENUM_NS(State)

} // namespace Player

Q_DECLARE_METATYPE(Player::State)

#endif // PLAYERSTATE_H
