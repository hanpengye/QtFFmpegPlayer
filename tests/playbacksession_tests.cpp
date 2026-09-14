#include "ffmpegplayer.h"
#include "playbackcontrol.h"
#include "playbacksession.h"

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <thread>

namespace {

QString createTestVideo(QTemporaryDir &directory)
{
    const QString path = directory.filePath(QStringLiteral("test.y4m"));
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly));
    file.write("YUV4MPEG2 W2 H2 F25:1 Ip A1:1 C420jpeg\n");
    for (int frameIndex = 0; frameIndex < 25; ++frameIndex) {
        file.write("FRAME\n");
        const char luminance = static_cast<char>(32 + frameIndex * 4);
        const char frame[] = {luminance, luminance, luminance, luminance,
                              static_cast<char>(128), static_cast<char>(128)};
        file.write(frame, sizeof(frame));
    }
    file.close();
    return path;
}

void testVideoOnlyPlaybackCanPauseAndDrain()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    auto control = std::make_shared<PlaybackControl>();

    std::atomic_int frames {0};
    std::atomic_int stateChanges {0};
    PlaybackSession::Callbacks callbacks;
    callbacks.frameReady = [&frames](const QImage &image) {
        assert(!image.isNull());
        frames.fetch_add(1);
    };
    callbacks.stateChanged = [&stateChanges](Player::State) {
        stateChanges.fetch_add(1);
    };

    PlaybackSession session(videoPath, control, nullptr, std::move(callbacks));
    PlaybackSession::Result result = PlaybackSession::Result::Error;
    std::thread playbackThread([&session, &result]() { result = session.execute(); });

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    control->pauseRequested.store(true);
    control->condition.notify_all();
    const int framesNearPause = frames.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    assert(frames.load() <= framesNearPause + 1);

    control->pauseRequested.store(false);
    control->condition.notify_all();
    playbackThread.join();

    assert(result == PlaybackSession::Result::Finished);
    assert(frames.load() == 25);
    assert(stateChanges.load() >= 1);
    assert(session.errorString().isEmpty());
}

void testMissingMediaReturnsError()
{
    auto control = std::make_shared<PlaybackControl>();
    PlaybackSession session(QStringLiteral("/path/that/does/not/exist.mp4"),
                            control,
                            nullptr,
                            {});
    assert(session.execute() == PlaybackSession::Result::Error);
    assert(!session.errorString().isEmpty());
}

void testExternalStopIsNotReportedAsFinished()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    auto control = std::make_shared<PlaybackControl>();

    std::atomic_int frames {0};
    PlaybackSession::Callbacks callbacks;
    callbacks.frameReady = [&frames](const QImage &) { frames.fetch_add(1); };
    PlaybackSession session(videoPath, control, nullptr, std::move(callbacks));
    PlaybackSession::Result result = PlaybackSession::Result::Error;
    std::thread playbackThread([&session, &result]() { result = session.execute(); });

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    control->stopRequested.store(true);
    control->condition.notify_all();
    playbackThread.join();

    assert(result == PlaybackSession::Result::Stopped);
    assert(frames.load() < 25);
    assert(session.errorString().isEmpty());
}

void testSessionCanStartFromRequestedPosition()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    auto control = std::make_shared<PlaybackControl>();
    control->seekPositionMs = 400;
    control->seekRequested.store(true);

    std::atomic_int firstFrameRed {-1};
    PlaybackSession::Callbacks callbacks;
    callbacks.frameReady = [&firstFrameRed](const QImage &image) {
        int expected = -1;
        firstFrameRed.compare_exchange_strong(expected, image.pixelColor(0, 0).red());
    };
    PlaybackSession session(videoPath, control, nullptr, std::move(callbacks));

    assert(session.execute() == PlaybackSession::Result::Finished);
    assert(session.errorString().isEmpty());
    assert(firstFrameRed.load() > 40);
}

void testPlayerCanRestartFromPositionAfterFinished()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    FfmpegPlayer player;

    player.loadFile(videoPath);
    assert(player.wait(3000));
    assert(player.state() == Player::State::Finished);

    std::atomic_int firstFrameRed {-1};
    QObject::connect(&player,
                     &FfmpegPlayer::frameReady,
                     &player,
                     [&firstFrameRed](const QImage &image) {
                         int expected = -1;
                         firstFrameRed.compare_exchange_strong(
                             expected, image.pixelColor(0, 0).red());
                     },
                     Qt::DirectConnection);
    player.loadFile(videoPath, 400);
    assert(player.wait(3000));

    assert(player.state() == Player::State::Finished);
    assert(firstFrameRed.load() > 40);
}

void testSeekToDurationPresentsLastFrame()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    auto control = std::make_shared<PlaybackControl>();

    std::atomic_int lastFrameRed {-1};
    PlaybackSession::Callbacks callbacks;
    callbacks.frameReady = [&lastFrameRed](const QImage &image) {
        lastFrameRed.store(image.pixelColor(0, 0).red());
    };
    PlaybackSession session(videoPath, control, nullptr, std::move(callbacks));
    PlaybackSession::Result result = PlaybackSession::Result::Error;
    std::thread playbackThread([&session, &result]() { result = session.execute(); });

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    {
        std::lock_guard<std::mutex> locker(control->mutex);
        control->seekPositionMs = 1000;
        control->seekRequested.store(true);
    }
    control->condition.notify_all();
    playbackThread.join();

    assert(result == PlaybackSession::Result::Finished);
    assert(session.errorString().isEmpty());
    assert(lastFrameRed.load() > 100);
}

void testPausedSeekToDurationAlsoFinishesOnLastFrame()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const QString videoPath = createTestVideo(directory);
    FfmpegPlayer player;
    std::atomic_int lastFrameRed {-1};
    QObject::connect(&player,
                     &FfmpegPlayer::frameReady,
                     &player,
                     [&lastFrameRed](const QImage &image) {
                         lastFrameRed.store(image.pixelColor(0, 0).red());
                     },
                     Qt::DirectConnection);

    player.loadFile(videoPath);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    player.pausePlayback();
    player.seekTo(1000);

    assert(player.wait(3000));
    assert(player.state() == Player::State::Finished);
    assert(lastFrameRed.load() > 100);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    testVideoOnlyPlaybackCanPauseAndDrain();
    testMissingMediaReturnsError();
    testExternalStopIsNotReportedAsFinished();
    testSessionCanStartFromRequestedPosition();
    testPlayerCanRestartFromPositionAfterFinished();
    testSeekToDurationPresentsLastFrame();
    testPausedSeekToDurationAlsoFinishesOnLastFrame();
    return 0;
}
