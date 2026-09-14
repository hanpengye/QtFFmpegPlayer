#ifndef PACKETQUEUE_H
#define PACKETQUEUE_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

extern "C" {
#include <libavcodec/packet.h>
}

class PacketQueue
{
public:
    enum class ItemType
    {
        Packet,
        Flush,
        EndOfStream
    };

    class Item
    {
    public:
        Item() = default;
        ~Item();

        Item(const Item &) = delete;
        Item &operator=(const Item &) = delete;
        Item(Item &&other) noexcept;
        Item &operator=(Item &&other) noexcept;

        ItemType type = ItemType::Packet;
        AVPacket *packet = nullptr;
        int serial = 0;
    };

    explicit PacketQueue(std::size_t maximumPackets = 64,
                         std::int64_t maximumBytes = 4 * 1024 * 1024);
    ~PacketQueue();

    PacketQueue(const PacketQueue &) = delete;
    PacketQueue &operator=(const PacketQueue &) = delete;

    bool pushPacket(const AVPacket *packet,
                    int serial,
                    const std::function<bool()> &shouldInterrupt);
    bool pushEndOfStream(int serial, const std::function<bool()> &shouldInterrupt);
    void clearAndPushFlush(int serial);
    bool pop(Item &item, const std::function<bool()> &shouldInterrupt);
    void clear();
    void wakeAll();

    std::size_t packetCount() const;
    std::int64_t byteSize() const;

private:
    bool pushItem(Item &&item, const std::function<bool()> &shouldInterrupt);
    void clearLocked();

    const std::size_t m_maximumPackets;
    const std::int64_t m_maximumBytes;
    mutable std::mutex m_mutex;
    std::condition_variable m_notEmpty;
    std::condition_variable m_notFull;
    std::deque<Item> m_items;
    std::int64_t m_byteSize = 0;
};

#endif // PACKETQUEUE_H
