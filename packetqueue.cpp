#include "packetqueue.h"

#include <chrono>
#include <utility>

PacketQueue::Item::~Item()
{
    if (packet != nullptr) {
        av_packet_free(&packet);
    }
}

PacketQueue::Item::Item(Item &&other) noexcept
    : type(other.type)
    , packet(other.packet)
    , serial(other.serial)
{
    other.packet = nullptr;
}

PacketQueue::Item &PacketQueue::Item::operator=(Item &&other) noexcept
{
    if (this == &other) {
        return *this;
    }

    if (packet != nullptr) {
        av_packet_free(&packet);
    }
    type = other.type;
    packet = other.packet;
    serial = other.serial;
    other.packet = nullptr;
    return *this;
}

PacketQueue::PacketQueue(std::size_t maximumPackets, std::int64_t maximumBytes)
    : m_maximumPackets(maximumPackets)
    , m_maximumBytes(maximumBytes)
{
}

PacketQueue::~PacketQueue()
{
    clear();
}

bool PacketQueue::pushPacket(const AVPacket *packet,
                             int serial,
                             const std::function<bool()> &shouldInterrupt)
{
    if (packet == nullptr) {
        return false;
    }

    Item item;
    item.type = ItemType::Packet;
    item.serial = serial;
    item.packet = av_packet_clone(packet);
    if (item.packet == nullptr) {
        return false;
    }
    return pushItem(std::move(item), shouldInterrupt);
}

bool PacketQueue::pushEndOfStream(int serial,
                                  const std::function<bool()> &shouldInterrupt)
{
    Item item;
    item.type = ItemType::EndOfStream;
    item.serial = serial;
    return pushItem(std::move(item), shouldInterrupt);
}

void PacketQueue::clearAndPushFlush(int serial)
{
    Item item;
    item.type = ItemType::Flush;
    item.serial = serial;

    {
        std::lock_guard<std::mutex> locker(m_mutex);
        clearLocked();
        m_items.emplace_back(std::move(item));
    }
    m_notEmpty.notify_all();
    m_notFull.notify_all();
}

bool PacketQueue::pop(Item &item, const std::function<bool()> &shouldInterrupt)
{
    std::unique_lock<std::mutex> locker(m_mutex);
    while (m_items.empty()) {
        if (shouldInterrupt()) {
            return false;
        }
        m_notEmpty.wait_for(locker, std::chrono::milliseconds(20));
    }

    item = std::move(m_items.front());
    m_items.pop_front();
    if (item.packet != nullptr) {
        m_byteSize -= item.packet->size;
    }
    locker.unlock();
    m_notFull.notify_all();
    return true;
}

void PacketQueue::clear()
{
    {
        std::lock_guard<std::mutex> locker(m_mutex);
        clearLocked();
    }
    m_notFull.notify_all();
}

void PacketQueue::wakeAll()
{
    m_notEmpty.notify_all();
    m_notFull.notify_all();
}

std::size_t PacketQueue::packetCount() const
{
    std::lock_guard<std::mutex> locker(m_mutex);
    return m_items.size();
}

std::int64_t PacketQueue::byteSize() const
{
    std::lock_guard<std::mutex> locker(m_mutex);
    return m_byteSize;
}

bool PacketQueue::pushItem(Item &&item,
                           const std::function<bool()> &shouldInterrupt)
{
    std::unique_lock<std::mutex> locker(m_mutex);
    const std::int64_t itemBytes = item.packet != nullptr ? item.packet->size : 0;
    while (m_items.size() >= m_maximumPackets
           || (itemBytes > 0 && !m_items.empty()
               && m_byteSize + itemBytes > m_maximumBytes)) {
        if (shouldInterrupt()) {
            return false;
        }
        m_notFull.wait_for(locker, std::chrono::milliseconds(20));
    }

    m_byteSize += itemBytes;
    m_items.emplace_back(std::move(item));
    locker.unlock();
    m_notEmpty.notify_one();
    return true;
}

void PacketQueue::clearLocked()
{
    m_items.clear();
    m_byteSize = 0;
}
