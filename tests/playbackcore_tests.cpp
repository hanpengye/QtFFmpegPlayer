#include "packetqueue.h"
#include "playbackclock.h"

#include <cassert>
#include <chrono>
#include <cstring>
#include <thread>

namespace {

void testPacketQueueOwnsPacketsAndMarkers()
{
    PacketQueue queue(2, 16);
    AVPacket *source = av_packet_alloc();
    assert(source != nullptr);
    assert(av_new_packet(source, 4) == 0);
    std::memcpy(source->data, "test", 4);

    assert(queue.pushPacket(source, 1, []() { return false; }));
    av_packet_free(&source);

    PacketQueue::Item item;
    assert(queue.pop(item, []() { return false; }));
    assert(item.type == PacketQueue::ItemType::Packet);
    assert(item.serial == 1);
    assert(item.packet != nullptr);
    assert(item.packet->size == 4);
    assert(std::memcmp(item.packet->data, "test", 4) == 0);

    queue.clearAndPushFlush(2);
    PacketQueue::Item flush;
    assert(queue.pop(flush, []() { return false; }));
    assert(flush.type == PacketQueue::ItemType::Flush);
    assert(flush.serial == 2);

    assert(queue.pushEndOfStream(2, []() { return false; }));
    PacketQueue::Item end;
    assert(queue.pop(end, []() { return false; }));
    assert(end.type == PacketQueue::ItemType::EndOfStream);
}

void testOversizedPacketCanEnterEmptyQueue()
{
    PacketQueue queue(1, 1);
    AVPacket *source = av_packet_alloc();
    assert(source != nullptr);
    assert(av_new_packet(source, 8) == 0);
    assert(queue.pushPacket(source, 0, []() { return false; }));
    av_packet_free(&source);

    PacketQueue::Item item;
    assert(queue.pop(item, []() { return false; }));
    assert(item.packet->size == 8);
}

void testPlaybackClockPauseResumeAndReset()
{
    PlaybackClock clock;
    clock.reset(100);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(clock.positionMs() >= 115);

    clock.pause();
    const std::int64_t pausedPosition = clock.positionMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(clock.positionMs() == pausedPosition);

    clock.reset(500);
    assert(clock.positionMs() == 500);
    clock.resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(clock.positionMs() >= 515);
}

} // namespace

int main()
{
    testPacketQueueOwnsPacketsAndMarkers();
    testOversizedPacketCanEnterEmptyQueue();
    testPlaybackClockPauseResumeAndReset();
    return 0;
}
