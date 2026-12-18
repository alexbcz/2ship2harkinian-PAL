#ifndef NETWORK_H
#define NETWORK_H

#ifdef ENABLE_MULTIPLAYER

#include "Stream.h"
#include "Wire.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

struct NetworkPacket {
    CoopWire::Message payload;
    uint64_t queuedNs = 0;
    bool closed = false;
};

namespace CoopNetwork {
constexpr size_t PacketLimit = 256;
constexpr size_t StorageLimit = 112 * 1024;
// Charge every entry for the packet and the maximum wire name.
constexpr size_t PacketStorage = sizeof(NetworkPacket) + CoopWire::MaxName;
constexpr size_t Capacity = std::min(PacketLimit, StorageLimit / PacketStorage);
constexpr size_t IncomingCapacity = Capacity - 1; // One slot for the session-close barrier.
constexpr size_t ReliableReserve = 100;
static_assert(IncomingCapacity >= ReliableReserve + 99);
} // namespace CoopNetwork

class Network {
  public:
    Network();
    virtual ~Network();
    std::atomic<bool> isEnabled{ false };
    std::atomic<bool> isConnected{ false };

    bool Enable(CoopTransport::Endpoint endpoint, CoopWire::Credential grant);
    void Disable();
    std::string Status() const;
    CoopWire::Credential SessionCredential() const;
    void TakeIncoming(std::deque<NetworkPacket>& packets);
    void QueueOutgoingPacket(CoopWire::Message packet);

  private:
    friend struct NetworkQueueTest;

    enum class QueueResult { Added, Replaced, Full };
    struct PacketQueue {
        std::deque<NetworkPacket> packets;
        size_t presenceCount = 0;

        QueueResult Push(NetworkPacket packet, size_t capacity);
        void Clear();
        CoopWire::Message PopFront();
    };

    struct Request {
        CoopTransport::Endpoint endpoint;
        CoopWire::Credential grant;
        uint64_t epoch;
    };

    mutable std::mutex mutex;
    std::condition_variable changed;
    std::thread worker;
    std::optional<Request> request;
    std::atomic<uint64_t> epoch{ 0 };
    std::atomic<bool> stopping{ false };
    std::string status = "Disconnected";
    CoopWire::Credential resume{};
    PacketQueue incoming, outgoing;

    void Run();
    void Connect(const Request& work);
    bool PushIncoming(uint64_t currentEpoch, CoopWire::Message packet);
    void Finish(uint64_t currentEpoch, std::string message, bool retry);
    void FinishLocked(std::string message, bool retry);
    void Pump(CoopTransport::Stream& stream, const Request& work, const CoopTransport::Cancelled& cancelled,
              std::string& error, bool& terminal, bool& welcomed);
};

#endif // ENABLE_MULTIPLAYER
#endif // NETWORK_H
