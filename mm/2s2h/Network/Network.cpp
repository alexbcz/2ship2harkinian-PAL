#include "Network.h"
#include "Diagnostics.h"

#ifdef ENABLE_MULTIPLAYER

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace {
using namespace CoopDiagnostics;
using namespace CoopTransport;
using namespace CoopWire;
using namespace std::chrono_literals;

constexpr const char* ReceiveSaturated = "Multiplayer receive queue exhausted by reliable events. Join the room again.";
constexpr const char* SendSaturated = "Multiplayer send queue exhausted by reliable events. Join the room again.";

bool IsPresence(const NetworkPacket& packet) {
    return !packet.closed && packet.payload.kind == Kind::Presence;
}

void Observe(Queue kind, const std::deque<NetworkPacket>& queue) {
    Collector::Instance().ObserveQueue(kind, queue.size(), queue.empty() ? 0 : queue.front().queuedNs);
}

uint64_t Stamp() {
    return Collector::Instance().Enabled() ? NowNs() : 0;
}

bool SendBatch(Stream& stream, std::span<const Message> messages, const Cancelled& cancelled, std::string& error) {
    std::array<uint8_t, 16 * (MaxBody + 2)> data;
    size_t size = 0;
    std::array<size_t, 16> ends{};
    for (size_t i = 0; i < messages.size(); ++i) {
        Frame frame;
        {
            Scope timing(Timer::Serialize);
            if (!Encode(messages[i], Side::Client, frame)) {
                if (messages[i].kind == Kind::Presence) {
                    Collector::Instance().Add(Counter::DecodeErrors);
                    continue;
                }
                Collector::Instance().Add(Counter::DecodeErrors);
                error = "Could not encode an outgoing reliable multiplayer message.";
                return false;
            }
        }
        std::memcpy(data.data() + size, frame.data.data(), frame.size);
        size += frame.size;
        ends[i] = size;
    }
    const auto deadline = Clock::now() + 3s;
    const size_t written = stream.Write(std::span(data).first(size), deadline, cancelled);
    auto& diagnostics = Collector::Instance();
    diagnostics.Add(Counter::BytesSent, written);
    for (size_t i = 0; i < messages.size(); ++i) {
        if (ends[i] != 0 && ends[i] <= written) {
            diagnostics.Add(messages[i].kind == Kind::Presence ? Counter::SentPresence : Counter::SentReliable);
        }
    }
    if (written != size) {
        error = Clock::now() >= deadline ? "Timed out writing multiplayer data." : "Multiplayer socket write failed.";
        return false;
    }
    return true;
}
} // namespace

Network::QueueResult Network::PacketQueue::Push(NetworkPacket packet, size_t capacity) {
    auto& diagnostics = Collector::Instance();
    if (IsPresence(packet)) {
        for (auto it = packets.rbegin(); it != packets.rend() && IsPresence(*it); ++it) {
            if (it->payload.id == packet.payload.id && it->payload.generation == packet.payload.generation &&
                it->payload.location == packet.payload.location) {
                *it = std::move(packet);
                diagnostics.Add(Counter::PresenceCoalesced);
                return QueueResult::Replaced;
            }
        }
        if (presenceCount >= capacity - CoopNetwork::ReliableReserve || packets.size() >= capacity) {
            diagnostics.Add(Counter::PresenceQueueDiscarded);
            return QueueResult::Full;
        }
        ++presenceCount;
    } else if (packets.size() >= capacity) {
        // A close marker can occupy the extra receive slot when the new
        // connection's Welcome arrives. Keep the marker and all reliable events.
        const auto needed = packets.size() - capacity + 1;
        if (presenceCount < needed) {
            return QueueResult::Full;
        }
        for (size_t i = 0; i < needed; ++i) {
            packets.erase(std::ranges::find_if(packets, IsPresence));
        }
        presenceCount -= needed;
        diagnostics.Add(Counter::PresenceEvictedForReliable, needed);
    }
    packets.push_back(std::move(packet));
    return QueueResult::Added;
}

void Network::PacketQueue::Clear() {
    packets.clear();
    presenceCount = 0;
}

Message Network::PacketQueue::PopFront() {
    presenceCount -= IsPresence(packets.front());
    auto packet = std::move(packets.front().payload);
    packets.pop_front();
    return packet;
}

Network::Network() {
    // The worker is stopped before the diagnostics singleton is destroyed.
    Collector::Instance();
}

Network::~Network() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    changed.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
}

bool Network::Enable(Endpoint endpoint, Credential grant) {
    if (!ValidEndpoint(endpoint) || grant == Credential{}) {
        return false;
    }
    std::lock_guard lock(mutex);
    if (isEnabled) {
        return false;
    }
    incoming.Clear();
    outgoing.Clear();
    Observe(Queue::Incoming, incoming.packets);
    Observe(Queue::Outgoing, outgoing.packets);
    resume = {};
    isConnected = false;
    request = Request{ std::move(endpoint), grant, ++epoch };
    isEnabled = true;
    status = "Connecting to Anchor...";
    if (!worker.joinable()) {
        worker = std::thread(&Network::Run, this);
    }
    changed.notify_one();
    return true;
}

void Network::Disable() {
    std::lock_guard lock(mutex);
    ++epoch;
    request.reset();
    isEnabled = false;
    isConnected = false;
    incoming.Clear();
    outgoing.Clear();
    resume = {};
    status = "Disconnected";
    Observe(Queue::Incoming, incoming.packets);
    Observe(Queue::Outgoing, outgoing.packets);
    changed.notify_one();
}

std::string Network::Status() const {
    std::lock_guard lock(mutex);
    return status;
}

Credential Network::SessionCredential() const {
    std::lock_guard lock(mutex);
    return isConnected ? resume : Credential{};
}

void Network::TakeIncoming(std::deque<NetworkPacket>& packets) {
    packets.clear();
    std::lock_guard lock(mutex);
    packets.swap(incoming.packets);
    incoming.presenceCount = 0;
    Observe(Queue::Incoming, incoming.packets);
    Observe(Queue::IncomingBatch, packets);
}

void Network::QueueOutgoingPacket(Message packet) {
    std::lock_guard lock(mutex);
    if (!isConnected) {
        return;
    }
    // Keep queued name storage bounded even if the caller reserved a larger buffer.
    if (packet.name.capacity() > MaxName) {
        if (packet.kind == Kind::State && packet.name.size() > MaxName) {
            ++epoch;
            Collector::Instance().Add(Counter::DecodeErrors);
            FinishLocked("Could not encode an outgoing reliable multiplayer message.", false);
            return;
        }
        std::string(packet.kind == Kind::State ? std::string_view(packet.name) : std::string_view{}).swap(packet.name);
    }
    const bool presence = packet.kind == Kind::Presence;
    const auto result = outgoing.Push({ std::move(packet), Stamp() }, CoopNetwork::Capacity);
    if (result != QueueResult::Full) {
        Collector::Instance().Add(presence ? Counter::PresenceQueued : Counter::ReliableQueued);
    } else if (!presence) {
        ++epoch;
        Collector::Instance().Add(Counter::OutgoingReliableSaturation);
        FinishLocked(SendSaturated, false);
        return;
    }
    Observe(Queue::Outgoing, outgoing.packets);
}

void Network::Run() {
    while (!stopping) {
        Request work;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return stopping || request.has_value(); });
            if (stopping) {
                return;
            }
            work = std::move(*request);
            request.reset();
        }
        Connect(work);
    }
}

bool Network::PushIncoming(uint64_t currentEpoch, Message packet) {
    std::lock_guard lock(mutex);
    if (epoch != currentEpoch) {
        return false;
    }
    const auto kind = packet.kind;
    const auto credential = packet.credential;
    const auto errorCode = packet.code;
    const auto result = incoming.Push({ std::move(packet), Stamp() }, CoopNetwork::IncomingCapacity);
    Observe(Queue::Incoming, incoming.packets);
    if (result == QueueResult::Full) {
        if (kind != Kind::Presence) {
            Collector::Instance().Add(Counter::IncomingReliableSaturation);
        }
        return kind == Kind::Presence;
    }
    Collector::Instance().Add(kind == Kind::Presence ? Counter::ReceivedPresence : Counter::ReceivedReliable);
    if (kind == Kind::Welcome) {
        resume = credential;
        isConnected = true;
        status = "Connected";
    } else if (kind == Kind::Error) {
        status = ErrorText(errorCode);
    }
    return true;
}

void Network::Finish(uint64_t currentEpoch, std::string message, bool retry) {
    std::lock_guard lock(mutex);
    if (epoch != currentEpoch) {
        return;
    }
    FinishLocked(std::move(message), retry);
}

void Network::FinishLocked(std::string message, bool retry) {
    const bool disconnected = isConnected.exchange(false);
    if (disconnected) {
        // This barrier has a dedicated slot, even when reliable events alone fill the queue.
        incoming.packets.push_back({ {}, Stamp(), true });
    }
    outgoing.Clear();
    Observe(Queue::Outgoing, outgoing.packets);
    Observe(Queue::Incoming, incoming.packets);
    Collector::Instance().ObserveNetworkFailure(message, disconnected);
    status = retry ? "Connection lost. Reconnecting to Anchor..." : std::move(message);
    isEnabled = retry;
    if (!retry) {
        resume = {};
    }
}

void Network::Connect(const Request& work) {
    const Cancelled cancelled = [&] { return stopping || epoch != work.epoch; };
    Credential credential = work.grant;
    bool reconnect = false;
    auto retryUntil = Clock::time_point{};
    while (!cancelled()) {
        std::string error;
        bool terminal = false;
        bool welcomed = false;
        {
            Stream stream;
            if (stream.Open(work.endpoint, cancelled, error)) {
                Message hello{ Kind::Hello };
                hello.credential = credential;
                hello.reconnect = reconnect;
                if (SendBatch(stream, std::span(&hello, 1), cancelled, error)) {
                    Pump(stream, work, cancelled, error, terminal, welcomed);
                } else {
                    error.insert(0, "Anchor handshake send failed. ");
                }
            }
        }
        if (cancelled()) {
            return;
        }
        if (welcomed) {
            credential = SessionCredential();
            retryUntil = Clock::now() + 25s;
            reconnect = true;
        }
        if (terminal || !reconnect || Clock::now() >= retryUntil) {
            Finish(work.epoch, std::move(error), false);
            return;
        }
        Finish(work.epoch, std::move(error), true);
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 500ms, cancelled);
    }
}

void Network::Pump(Stream& stream, const Request& work, const Cancelled& cancelled, std::string& error, bool& terminal,
                   bool& welcomed) {
    std::array<uint8_t, 4096 + MaxBody + 2> buffer;
    size_t used = 0;
    auto pingAt = Clock::now() + 5s;
    auto readDeadline = Clock::now() + 6s;
    while (!cancelled() && Clock::now() < readDeadline) {
        const int got = stream.Read(std::span(buffer).subspan(used));
        if (got < 0) {
            error = got == Stream::PeerClosed
                        ? (used ? "Anchor closed the connection mid-frame." : "Anchor closed the connection.")
                        : "Multiplayer socket read failed.";
            return;
        }
        if (got > 0) {
            Collector::Instance().Add(Counter::BytesReceived, static_cast<size_t>(got));
            used += static_cast<size_t>(got);
            size_t parsed = 0;
            while (used - parsed >= 2) {
                const auto length = BodyLength(std::span<const uint8_t, 2>(buffer.data() + parsed, 2));
                if (length == 0 || length > MaxBody) {
                    Collector::Instance().Add(Counter::DecodeErrors);
                    error = "Anchor sent an invalid frame length.";
                    terminal = true;
                    return;
                }
                if (used - parsed < static_cast<size_t>(length) + 2) {
                    break;
                }
                Message message;
                {
                    Scope timing(Timer::Deserialize);
                    if (!Decode(std::span(buffer).subspan(parsed + 2, length), Side::Server, message)) {
                        Collector::Instance().Add(Counter::DecodeErrors);
                        error = "Anchor sent invalid multiplayer data.";
                        terminal = true;
                        return;
                    }
                }
                parsed += length + 2;
                if (message.kind == Kind::Error && (!welcomed || message.code != Code::Unauthorized)) {
                    error = ErrorText(message.code);
                    terminal = true;
                    return;
                }
                if (welcomed == (message.kind == Kind::Welcome)) {
                    error = "Anchor sent an unexpected handshake response.";
                    terminal = true;
                    return;
                }
                welcomed = true;
                readDeadline = Clock::now() + 16s;
                if (message.kind == Kind::Pong) {
                    Collector::Instance().Add(Counter::ReceivedReliable);
                } else if (!PushIncoming(work.epoch, std::move(message))) {
                    error = ReceiveSaturated;
                    terminal = true;
                    return;
                }
            }
            used -= parsed;
            if (parsed != 0 && used != 0) {
                std::memmove(buffer.data(), buffer.data() + parsed, used);
            }
        }
        if (welcomed && Clock::now() >= pingAt) {
            const Message ping{ Kind::Ping };
            if (!SendBatch(stream, std::span(&ping, 1), cancelled, error)) {
                error.insert(0, "Anchor ping send failed. ");
                return;
            }
            pingAt = Clock::now() + 5s;
        }
        std::array<Message, 16> batch;
        size_t count = 0;
        {
            std::lock_guard lock(mutex);
            if (epoch != work.epoch) {
                return;
            }
            const auto stamp = outgoing.packets.empty() ? 0 : outgoing.packets.front().queuedNs;
            while (count < batch.size() && !outgoing.packets.empty()) {
                batch[count++] = outgoing.PopFront();
            }
            if (count != 0) {
                Observe(Queue::Outgoing, outgoing.packets);
                Collector::Instance().ObserveQueue(Queue::OutgoingBatch, count, stamp);
            }
        }
        if (count != 0) {
            const bool sent = SendBatch(stream, std::span(batch).first(count), cancelled, error);
            Collector::Instance().ObserveQueue(Queue::OutgoingBatch, 0, 0);
            if (!sent) {
                return;
            }
        }
        if (count == 0 && got == 0) {
            stream.WaitRead(10ms);
        }
    }
    error = welcomed ? "Timed out waiting for Anchor traffic." : "Timed out waiting for the Anchor handshake.";
}

#endif // ENABLE_MULTIPLAYER
